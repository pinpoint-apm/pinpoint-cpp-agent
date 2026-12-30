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

#include <gtest/gtest.h>
#include <gmock/gmock.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <iterator>
#include <mutex>
#include <optional>
#include <thread>
#include <memory>
#include <string>
#include <map>

#include "../src/agent.h"
#include "../src/grpc.h"
#include "../src/config.h"
#include "../src/noop.h"
#include "../src/object_name.h"
#include "../src/span.h"
#include "../src/stat.h"
#include "../src/url_stat.h"
#include "../src/logging.h"
#include "../include/pinpoint/tracer.h"
#include "mock_helpers.h"
#include "testable_grpc.h"

namespace pinpoint {

// --- Helper to build a valid Config ---

static std::shared_ptr<Config> make_test_config() {
    auto cfg = std::make_shared<Config>();
    cfg->enable = true;
    cfg->app_name_ = "test-app";
    cfg->agent_id_ = "test-agent-id";
    cfg->agent_name_ = "test-agent-name";
    cfg->collector.host = "127.0.0.1";
    cfg->collector.agent_port = 9991;
    cfg->collector.span_port = 9993;
    cfg->collector.stat_port = 9992;
    cfg->span.queue_size = 1024;
    cfg->span.event_chunk_size = 10;
    cfg->span.max_event_depth = 32;
    cfg->stat.enable = true;
    cfg->stat.collect_interval = 5000;
    cfg->http.url_stat.enable = true;
    cfg->http.url_stat.limit = 1024;
    cfg->http.url_stat.trim_path_depth = 3;
    cfg->sampling.type = "counter";
    cfg->sampling.counter_rate = 1;
    cfg->sql.enable_raw_sql_cache = true;
    return cfg;
}

// --- Helper to create AgentImpl with mock gRPC clients ---

static std::shared_ptr<AgentImpl> make_test_agent(std::shared_ptr<Config> cfg,
                                                  size_t cache_size = AgentImpl::kDefaultCacheSize,
                                                  const AgentOptions& options = {}) {
    auto clients = make_testable_grpc_clients(cfg);

    // createShared mirrors production (StartAgent): the SharedDeleter keeps
    // the final release bounded when a test drops the last reference
    // without calling Shutdown().
    auto agent = AgentImpl::createShared(
        cfg,
        std::move(clients.agent),
        std::move(clients.metadata),
        std::move(clients.span),
        std::move(clients.stats),
        nullptr,
        DEFAULT_APP_TYPE,
        cache_size);
    // Construction is cold; bring the agent online so the worker threads run
    // (mirrors the production StartAgent() sequence). Options are only needed
    // by tests that exercise the config-file watcher.
    agent->setOptions(options);
    agent->Start();
    return agent;
}

// --- Test fixture ---

class AgentImplTest : public ::testing::Test {
protected:
    void SetUp() override {
        cfg_ = make_test_config();
        agent_ = make_test_agent(cfg_);
        // Wait for the initial AgentInfo send to succeed and enable the agent.
        wait_until_enabled();
    }

    void TearDown() override {
        if (agent_) {
            agent_->Shutdown();
            agent_.reset();
        }
    }

    void wait_until_enabled(int timeout_ms = 3000) {
        wait_agent_enabled(agent_, timeout_ms);
    }

    static void wait_agent_enabled(const std::shared_ptr<AgentImpl>& agent, int timeout_ms = 3000) {
        wait_for_condition([&] { return agent->Enable(); }, std::chrono::milliseconds(timeout_ms));
    }

    std::shared_ptr<Config> cfg_;
    std::shared_ptr<AgentImpl> agent_;
};

// --- Tests ---

TEST_F(AgentImplTest, EnableAfterInit) {
    EXPECT_TRUE(agent_->Enable());
}

// recordServerHeader() / recordClientHeader() are the agent-side recorders a
// span falls back to when it carries no runtime snapshot. A live agent
// records exactly the configured headers; an unknown header type, or an agent
// that is shut down, records nothing.
TEST_F(AgentImplTest, AgentRecordsConfiguredHttpHeadersForSpansWithoutARuntime) {
    auto cfg = make_test_config();
    cfg->http.server.rec_request_header = {"X-Request-Id"};
    cfg->http.client.rec_request_header = {"X-Client-Tag"};
    auto agent = make_test_agent(cfg);
    wait_agent_enabled(agent);
    ASSERT_TRUE(agent->Enable());

    MockHeaderReader headers;
    headers.SetHeader("X-Request-Id", "req-1");
    headers.SetHeader("X-Client-Tag", "client-1");
    headers.SetHeader("X-Unconfigured", "not recorded");

    using Recorded = std::vector<std::pair<int32_t, std::pair<std::string, std::string>>>;
    const auto recorded = [](const PinpointAnnotation& annotation) {
        Recorded out;
        for (const auto& [key, data] : annotation.getAnnotations()) {
            if (const auto* header = std::get_if<std::pair<std::string, std::string>>(&data.data)) {
                out.emplace_back(key, *header);
            }
        }
        return out;
    };

    PinpointAnnotation server;
    agent->recordServerHeader(HTTP_REQUEST, headers, &server);
    EXPECT_EQ(recorded(server),
              (Recorded{{ANNOTATION_HTTP_REQUEST_HEADER, {"X-Request-Id", "req-1"}}}));

    PinpointAnnotation client;
    agent->recordClientHeader(HTTP_REQUEST, headers, &client);
    EXPECT_EQ(recorded(client),
              (Recorded{{ANNOTATION_HTTP_REQUEST_HEADER, {"X-Client-Tag", "client-1"}}}));

    PinpointAnnotation unknown_type;
    agent->recordServerHeader(static_cast<HeaderType>(HTTP_COOKIE + 1), headers, &unknown_type);
    EXPECT_TRUE(recorded(unknown_type).empty()) << "a header type past HTTP_COOKIE is ignored";

    agent->Shutdown();
    PinpointAnnotation after_shutdown;
    agent->recordServerHeader(HTTP_REQUEST, headers, &after_shutdown);
    EXPECT_TRUE(recorded(after_shutdown).empty()) << "a shut-down agent records nothing";
}

// Start() reports whether initialization is running: true on the first call
// and on idempotent repeats, false once the agent was shut down. StartAgent()
// relies on this to publish only successfully launched agents as the global
// instance — a synchronous launch failure must never install a permanently
// cold agent that later StartAgent() calls would keep returning.
TEST(AgentStartResultTest, StartReportsLaunchRepeatAndShutdownRefusal) {
    auto cfg = make_test_config();
    auto clients = make_testable_grpc_clients(cfg);
    // createShared, never make_shared: production (StartAgent) attaches the
    // SharedDeleter to every shared-owned agent, and the deadline-expiry
    // deferred-destroy path assumes it runs at final release.
    auto agent = AgentImpl::createShared(
        cfg, std::move(clients.agent), std::move(clients.metadata),
        std::move(clients.span), std::move(clients.stats));

    EXPECT_TRUE(agent->Start()) << "first Start() must report a successful launch";
    EXPECT_TRUE(agent->Start()) << "a repeated Start() is a successful no-op";

    agent->Shutdown();
    EXPECT_FALSE(agent->Start()) << "a shut-down agent must refuse Start()";
}

TEST(AgentLifetimeTest, UnsampledSpanDoesNotPinAgentAndOutlivesItSafely) {
    auto cfg = make_test_config();
    cfg->sampling.counter_rate = 0;  // never sample → NewSpan yields UnsampledSpan
    auto agent = make_test_agent(cfg);
    ASSERT_TRUE(wait_for_condition([&] { return agent->Enable(); }, std::chrono::seconds(3)));

    auto span = agent->NewSpan("lifetime-op", "/lifetime");
    ASSERT_FALSE(span->IsSampled());
    // A real UnsampledSpan, not the noop singleton (which has span id 0).
    ASSERT_NE(span->GetSpanId(), 0);
    span->SetUrlStat("/lifetime", "GET", 200);

    std::weak_ptr<AgentImpl> observer = agent;
    agent->Shutdown();
    agent.reset();
    EXPECT_TRUE(observer.expired())
        << "an unsampled span must not keep the agent alive";

    // Records into the runtime-owned sinks (the url stat is dropped by the
    // sink's shutdown gate); under ASan/TSan this is the use-after-free probe.
    span->EndSpan();
    span.reset();
}

// The production path for an async child of an unsampled request: NewSpan
// admits an UnsampledSpan with a runtime snapshot, and its async child must
// still propagate `Pinpoint-Sampled: s0`. The child is ended on another thread
// after the parent and the agent are both gone.
TEST(AgentLifetimeTest, UnsampledSpanAsyncChildPropagatesS0AndOutlivesParentAndAgent) {
    auto cfg = make_test_config();
    cfg->sampling.counter_rate = 0;  // never sample → NewSpan yields UnsampledSpan
    auto agent = make_test_agent(cfg);
    ASSERT_TRUE(wait_for_condition([&] { return agent->Enable(); }, std::chrono::seconds(3)));

    auto span = agent->NewSpan("async-parent", "/async");
    ASSERT_FALSE(span->IsSampled());
    ASSERT_NE(span->GetSpanId(), 0);
    auto child = span->NewAsyncSpan("async-child");
    ASSERT_NE(child, nullptr);
    EXPECT_NE(child, noopSpan());
    EXPECT_EQ(child, unsampledAsyncSpan());

    span->EndSpan();
    span.reset();
    agent->Shutdown();
    agent.reset();

    std::optional<std::string> sampled;
    size_t header_count = 0;
    std::thread([&, child = std::move(child)]() mutable {
        MockTraceContextWriter writer;
        child->NewAsyncSpan("nested")->NewSpanEvent("call")->InjectContext(writer);
        child->NewSpanEvent("call")->InjectContext(writer);
        if (auto value = writer.Get(HEADER_SAMPLED)) {
            sampled.emplace(*value);
        }
        header_count = writer.Size();
        child->EndSpan();
        child.reset();
    }).join();

    EXPECT_EQ(sampled, std::optional<std::string>("s0"));
    EXPECT_EQ(header_count, 1u);
}

// Start() blocks signals only while it spawns the agent threads (so they
// inherit a blocked mask); the calling thread's own mask must be restored
// before Start() returns — the host's signal handling must not be altered.
TEST(AgentSignalMaskTest, StartRestoresCallerSignalMask) {
    sigset_t before;
    ASSERT_EQ(pthread_sigmask(SIG_BLOCK, nullptr, &before), 0);

    auto cfg = make_test_config();
    auto agent = make_test_agent(cfg);

    sigset_t after;
    ASSERT_EQ(pthread_sigmask(SIG_BLOCK, nullptr, &after), 0);
    for (const int sig : {SIGTERM, SIGINT, SIGHUP, SIGQUIT, SIGUSR1, SIGUSR2}) {
        EXPECT_EQ(sigismember(&before, sig), sigismember(&after, sig))
            << "signal " << sig << " mask changed across Start()";
    }

    agent->Shutdown();
}

TEST_F(AgentImplTest, GetConfigReturnsCorrectValues) {
    EXPECT_EQ(agent_->getAppName(), "test-app");
    EXPECT_EQ(agent_->getAppType(), 1300);
    EXPECT_EQ(agent_->getAgentId(), "test-agent-id");
    EXPECT_EQ(agent_->getConfig()->agent_name_, "test-agent-name");
    EXPECT_NE(agent_->getStartTime(), 0);
}

TEST_F(AgentImplTest, GetConfigReturnsSharedPtr) {
    auto config = agent_->getConfig();
    ASSERT_NE(config, nullptr);
    EXPECT_EQ(config->app_name_, "test-app");
}

TEST_F(AgentImplTest, GetConfigSnapshotTracksReloadedGenerations) {
    auto first = std::make_shared<Config>(*cfg_);
    first->revision = 1;
    first->http.server.rec_request_header = {"X-First"};
    agent_->reloadConfig(first);
    auto snapshot = agent_->GetConfigSnapshot();
    EXPECT_EQ(snapshot.revision, 1);
    EXPECT_EQ(snapshot.application_name, "test-app");
    EXPECT_EQ(snapshot.max_event_depth, 32);
    EXPECT_EQ(snapshot.http_server_headers[HTTP_REQUEST],
              std::vector<std::string>{"X-First"});

    // A span created now reports the same revision, and a reload moves both.
    auto span = agent_->NewSpan("op", "/rpc");
    EXPECT_EQ(span->GetConfigRevision(), 1);
    span->EndSpan();

    auto next = std::make_shared<Config>(*first);
    next->revision = 2;
    next->http.server.rec_request_header = {"X-Reloaded"};
    agent_->reloadConfig(next);
    snapshot = agent_->GetConfigSnapshot();
    EXPECT_EQ(snapshot.revision, 2);
    EXPECT_EQ(snapshot.http_server_headers[HTTP_REQUEST],
              std::vector<std::string>{"X-Reloaded"});
}

TEST_F(AgentImplTest, GenerateTraceIdIncrementsSequence) {
    auto tid1 = agent_->generateTraceId();
    auto tid2 = agent_->generateTraceId();

    EXPECT_EQ(tid1.agentId(), "test-agent-id");
    EXPECT_EQ(tid2.agentId(), "test-agent-id");
    EXPECT_EQ(tid1.StartTime, tid2.StartTime);
    EXPECT_LT(tid1.Sequence, tid2.Sequence);
}

// TraceIdVersion: 2 — a new transaction gets a 16-byte id in its canonical
// 22-character form, and a V1 id from a caller is still continued.
TEST_F(AgentImplTest, TraceIdVersion2CreatesV2IdsAndContinuesV1) {
    auto cfg = make_test_config();
    cfg->trace_id_version_ = 2;
    auto agent = make_test_agent(cfg);

    const auto tid1 = agent->generateTraceId();
    const auto tid2 = agent->generateTraceId();
    for (const auto& tid : {tid1, tid2}) {
        ASSERT_EQ(tid.agentId().size(), 22u);
        const auto bytes = base64_decode_uuid(tid.agentId());
        ASSERT_TRUE(bytes.has_value());
        EXPECT_EQ(base64_encode_uuid(*bytes), tid.agentId()) << "canonical form";
        EXPECT_EQ(tid.toString(), std::string(tid.agentId()) + "^2^0");
        EXPECT_EQ(TraceId::parseTraceId(tid.toString()).toString(), tid.toString());
    }
    EXPECT_NE(tid1.agentId(), tid2.agentId());

    for (int i = 0; i < 500 && !agent->Enable(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    ASSERT_TRUE(agent->Enable());
    auto root = agent->NewSpan("test-op", "/test/rpc");
    const auto root_id = TraceId::parseTraceId(root->GetTraceId());
    EXPECT_EQ(root_id.agentId().size(), 22u) << root->GetTraceId();
    EXPECT_EQ(root_id.StartTime, TraceId::kVersion2);
    root->EndSpan();

    std::map<std::string, std::string> headers{
        {std::string(HEADER_TRACE_ID), "upstream-agent^1700000000^7"},
        {std::string(HEADER_SPAN_ID), "555"},
        {std::string(HEADER_PARENT_SPAN_ID), "111"},
    };
    auto continued = agent->NewSpan("test-op", "/test/rpc", "", headers);
    EXPECT_EQ(continued->GetTraceId(), "upstream-agent^1700000000^7");
    continued->EndSpan();
    agent->Shutdown();
}

TEST_F(AgentImplTest, NewSpanReturnsValidSpan) {
    auto span = agent_->NewSpan("test-op", "/test/rpc");
    ASSERT_NE(span, nullptr);
}

TEST_F(AgentImplTest, NewSpanWithReaderReturnsValidSpan) {
    NoopTraceContextReader reader;
    auto span = agent_->NewSpan("test-op", "/test/rpc", reader);
    ASSERT_NE(span, nullptr);
}

TEST_F(AgentImplTest, NewSpanWithMethodReturnsValidSpan) {
    NoopTraceContextReader reader;
    auto span = agent_->NewSpan("test-op", "/test/rpc", "GET", reader);
    ASSERT_NE(span, nullptr);
}

TEST_F(AgentImplTest, NewSpanWithValidTraceIdHeaderIsSampled) {
    // counter_rate=1 → the request is sampled; a well-formed inbound trace id
    // parses, so the continued trace is recorded as a real (sampled) span.
    MockTraceContextReader reader;
    reader.SetContext(HEADER_TRACE_ID, "upstream-agent^1700000000^7");
    reader.SetContext(HEADER_SPAN_ID, "555");
    reader.SetContext(HEADER_PARENT_SPAN_ID, "111");
    auto span = agent_->NewSpan("test-op", "/test/rpc", reader);
    ASSERT_NE(span, nullptr);
    EXPECT_TRUE(span->IsSampled()) << "a valid continued trace should be sampled";
}

TEST_F(AgentImplTest, NewSpanWithHeaderMapExtractsContext) {
    // The map-based creator runs the same extraction funnel as a reader.
    std::map<std::string, std::string> headers{
        {std::string(HEADER_TRACE_ID), "upstream-agent^1700000000^7"},
        {std::string(HEADER_SPAN_ID), "555"},
        {std::string(HEADER_PARENT_SPAN_ID), "111"},
    };
    auto span = agent_->NewSpan("test-op", "/test/rpc", "", headers);
    ASSERT_NE(span, nullptr);
    EXPECT_TRUE(span->IsSampled()) << "a valid continued trace should be sampled";
    EXPECT_EQ(span->GetTraceId(), "upstream-agent^1700000000^7");
}

TEST_F(AgentImplTest, NewSpanWithEmptyHeaderMapStartsFreshTrace) {
    auto span = agent_->NewSpan("test-op", "/test/rpc", "", {});
    ASSERT_NE(span, nullptr);
    EXPECT_TRUE(span->IsSampled()) << "no inbound context starts a fresh sampled trace";
}

TEST_F(AgentImplTest, NewSpanWithHeaderMapAndMethodExtractsContext) {
    // An unfiltered method must not change what the header map yields.
    std::map<std::string, std::string> headers{
        {std::string(HEADER_TRACE_ID), "upstream-agent^1700000000^7"},
        {std::string(HEADER_SPAN_ID), "555"},
        {std::string(HEADER_PARENT_SPAN_ID), "111"},
    };
    auto span = agent_->NewSpan("test-op", "/test/rpc", "GET", headers);
    ASSERT_NE(span, nullptr);
    EXPECT_TRUE(span->IsSampled()) << "a valid continued trace should be sampled";
    EXPECT_EQ(span->GetTraceId(), "upstream-agent^1700000000^7");
}

// The map overload is the agent's own TraceContextReader adapter, so it owes
// the case-insensitive matching tracer.h demands of HTTP-backed readers:
// HTTP/2/3 deliver every field name lowercase, and a binding layer that dumps
// the request headers as-is must still continue the trace.
TEST_F(AgentImplTest, NewSpanWithLowercaseHeaderMapKeysContinuesTrace) {
    std::map<std::string, std::string> headers{
        {"pinpoint-traceid", "upstream-agent^1700000000^7"},
        {"pinpoint-spanid", "555"},
        {"pinpoint-pspanid", "111"},
    };
    auto span = agent_->NewSpan("test-op", "/test/rpc", "GET", headers);
    ASSERT_NE(span, nullptr);
    EXPECT_TRUE(span->IsSampled()) << "a valid continued trace should be sampled";
    EXPECT_EQ(span->GetTraceId(), "upstream-agent^1700000000^7");
}

TEST_F(AgentImplTest, NewSpanWithMixedCaseHeaderMapKeysContinuesTrace) {
    std::map<std::string, std::string> headers{
        {"Pinpoint-TraceId", "upstream-agent^1700000000^7"},
        {"PINPOINT-SPANID", "555"},
        {"pinpoint-PSpanId", "111"},
    };
    auto span = agent_->NewSpan("test-op", "/test/rpc", "", headers);
    ASSERT_NE(span, nullptr);
    EXPECT_TRUE(span->IsSampled()) << "a valid continued trace should be sampled";
    EXPECT_EQ(span->GetTraceId(), "upstream-agent^1700000000^7");
}

TEST_F(AgentImplTest, NewSpanWithLowercaseSampledHeaderIsHonored) {
    // The fallback must cover every header the funnel reads, not just the
    // trace id: a lowercase s0 still short-circuits to an unsampled span.
    std::map<std::string, std::string> headers{
        {"pinpoint-traceid", "upstream-agent^1700000000^7"},
        {"pinpoint-spanid", "555"},
        {"pinpoint-pspanid", "111"},
        {"pinpoint-sampled", "s0"},
    };
    auto span = agent_->NewSpan("test-op", "/test/rpc", "", headers);
    ASSERT_NE(span, nullptr);
    EXPECT_FALSE(span->IsSampled()) << "a lowercase Pinpoint-Sampled: s0 must still be honored";
}

// A map holding only keys the agent does not know starts a fresh transaction
// and leaves a throttled warning behind, so the operator can see why every
// request became its own trace.
TEST_F(AgentImplTest, NewSpanWithUnrecognizedHeaderMapKeysStartsFreshTraceAndWarns) {
    struct LoggerGuard {
        ~LoggerGuard() { Logger::getInstance().setSink({}); }
    } logger_guard;
    std::vector<std::string> captured;
    std::mutex captured_mutex;
    Logger::getInstance().setLogLevel("info");
    Logger::getInstance().setSink([&](const char* level, const char* message) {
        std::lock_guard<std::mutex> lock(captured_mutex);
        if (std::string_view(level) == "warning") {
            captured.emplace_back(message);
        }
    });

    std::map<std::string, std::string> headers{
        {"X-Request-Id", "abc"},
        {"Content-Type", "text/plain"},
    };
    auto span = agent_->NewSpan("test-op", "/test/rpc", "", headers);
    ASSERT_NE(span, nullptr);
    EXPECT_TRUE(span->IsSampled()) << "unrecognized headers start a fresh sampled trace";
    EXPECT_FALSE(span->GetTraceId().empty());

    Logger::getInstance().setSink({});
    std::lock_guard<std::mutex> lock(captured_mutex);
    const auto warned = std::any_of(captured.begin(), captured.end(), [](const std::string& line) {
        return line.find("Pinpoint headers present but unrecognized") != std::string::npos;
    });
    EXPECT_TRUE(warned) << "expected a throttled warning about unrecognized Pinpoint headers";
}

// An unsampled upstream sends only Pinpoint-Sampled: s0 and no trace id.
// That is the protocol's normal path (99% of requests at 1% sampling), so it
// must yield an unsampled span without the "unrecognized headers" warning.
TEST_F(AgentImplTest, NewSpanWithSampledS0OnlyHeaderMapIsUnsampledAndQuiet) {
    struct LoggerGuard {
        ~LoggerGuard() { Logger::getInstance().setSink({}); }
    } logger_guard;
    std::vector<std::string> captured;
    std::mutex captured_mutex;
    Logger::getInstance().setLogLevel("info");
    Logger::getInstance().setSink([&](const char* level, const char* message) {
        std::lock_guard<std::mutex> lock(captured_mutex);
        if (std::string_view(level) == "warning") {
            captured.emplace_back(message);
        }
    });

    std::map<std::string, std::string> headers{{"Pinpoint-Sampled", "s0"}};
    auto span = agent_->NewSpan("test-op", "/test/rpc", "", headers);
    ASSERT_NE(span, nullptr);
    EXPECT_FALSE(span->IsSampled()) << "s0-only propagation must continue as unsampled";

    Logger::getInstance().setSink({});
    std::lock_guard<std::mutex> lock(captured_mutex);
    const auto warned = std::any_of(captured.begin(), captured.end(), [](const std::string& line) {
        return line.find("Pinpoint headers present but unrecognized") != std::string::npos;
    });
    EXPECT_FALSE(warned) << "s0-only propagation is a normal path and must not warn";
}

TEST_F(AgentImplTest, NewSpanWithMalformedTraceIdInHeaderMapStartsFreshTrace) {
    std::map<std::string, std::string> headers{
        {std::string(HEADER_TRACE_ID), "this-is-not-a-valid-trace-id"},
        {std::string(HEADER_SPAN_ID), "555"},
        {std::string(HEADER_PARENT_SPAN_ID), "111"},
    };
    auto span = agent_->NewSpan("test-op", "/test/rpc", "", headers);
    ASSERT_NE(span, nullptr);
    EXPECT_TRUE(span->IsSampled()) << "a malformed inbound trace id starts a fresh sampled trace";
    EXPECT_FALSE(span->GetTraceId().empty());
    EXPECT_NE(span->GetTraceId(), "this-is-not-a-valid-trace-id");
}

TEST_F(AgentImplTest, NewSpanWithMalformedTraceIdHeaderStartsFreshTrace) {
    MockTraceContextReader reader;
    reader.SetContext(HEADER_TRACE_ID, "this-is-not-a-valid-trace-id");
    reader.SetContext(HEADER_SPAN_ID, "555");
    reader.SetContext(HEADER_PARENT_SPAN_ID, "111");
    auto span = agent_->NewSpan("test-op", "/test/rpc", reader);
    ASSERT_NE(span, nullptr);
    EXPECT_TRUE(span->IsSampled()) << "a malformed inbound trace id starts a fresh sampled trace";
    EXPECT_NE(span->GetSpanId(), 555) << "a fresh trace must not adopt the upstream span id";
}

TEST_F(AgentImplTest, NewSpanWithEmptyTraceIdHeaderStartsFreshTrace) {
    MockTraceContextReader reader;
    reader.SetContext(HEADER_TRACE_ID, "");
    reader.SetContext(HEADER_SPAN_ID, "555");
    reader.SetContext(HEADER_PARENT_SPAN_ID, "111");

    auto span = agent_->NewSpan("test-op", "/test/rpc", reader);
    ASSERT_NE(span, nullptr);
    EXPECT_TRUE(span->IsSampled()) << "a blank trace id must start a fresh sampled trace, not a noop span";
    EXPECT_FALSE(span->GetTraceId().empty()) << "the fresh trace needs a generated trace id";
    EXPECT_NE(span->GetSpanId(), 555)
        << "a fresh trace must not adopt the upstream span id either";
}

TEST_F(AgentImplTest, NewSpanWithEmptyTraceIdInHeaderMapStartsFreshTrace) {
    // Same funnel through the map-based creator.
    std::map<std::string, std::string> headers{
        {std::string(HEADER_TRACE_ID), ""},
    };
    auto span = agent_->NewSpan("test-op", "/test/rpc", "", headers);
    ASSERT_NE(span, nullptr);
    EXPECT_TRUE(span->IsSampled()) << "a blank trace id must start a fresh sampled trace, not a noop span";
    EXPECT_FALSE(span->GetTraceId().empty());
}

// ========== Inbound trace-header combinations ==========

namespace {
    constexpr std::string_view kInboundTxid = "upstream-agent^1700000000^7";

    struct HeaderCombination {
        std::string_view name;
        std::optional<std::string_view> trace_id;       // nullopt = header absent
        std::optional<std::string_view> span_id;
        std::optional<std::string_view> parent_span_id;
        bool continued;
    };

    const HeaderCombination kHeaderCombinations[] = {
        {"all three present",   kInboundTxid, "555", "111", true},
        {"span id absent",      kInboundTxid, std::nullopt, "111", false},
        {"parent span id absent", kInboundTxid, "555", std::nullopt, false},
        {"both id headers absent", kInboundTxid, std::nullopt, std::nullopt, false},
        {"trace id absent",     std::nullopt, "555", "111", false},
        {"trace id blank",      std::string_view{""}, "555", "111", false},
        {"trace id malformed",  std::string_view{"not-a-trace-id"}, "555", "111", false},
        {"span id malformed",   kInboundTxid, "not-a-number", "111", true},
    };
}  // namespace

// Own fixture: the table drains the agent stats to see which sampler ran, so
// the periodic stats collector must not be running to drain them first.
class TraceHeaderCombinationTest : public AgentImplTest {
protected:
    void SetUp() override {
        cfg_ = make_test_config();
        cfg_->stat.enable = false;
        agent_ = make_test_agent(cfg_);
        wait_until_enabled();
        ASSERT_TRUE(agent_->Enable());
    }

    // Which sampler ran, read off the counters it increments. counter_rate=1
    // and no throughput limits, so both samplers admit every request and the
    // sampled_* counter is the one that moves.
    bool sampledAsContinue() {
        AgentStatsSnapshot snapshot;
        agent_->getAgentStats().collectAgentStat(snapshot);
        EXPECT_EQ(snapshot.num_sample_new_ + snapshot.num_sample_cont_, 1)
            << "exactly one sampler decision per request";
        EXPECT_EQ(snapshot.num_unsample_new_ + snapshot.num_unsample_cont_, 0);
        return snapshot.num_sample_cont_ == 1;
    }

    void drainStats() {
        AgentStatsSnapshot snapshot;
        agent_->getAgentStats().collectAgentStat(snapshot);
    }

    // One request with a complete trace header set plus @p inbound_namespace
    // (nullopt = header absent): which sampler ran and what was adopted.
    void expectNamespaceDecision(std::string_view name,
                                 std::optional<std::string_view> inbound_namespace, bool continued) {
        SCOPED_TRACE(std::string(name));
        drainStats();

        MockTraceContextReader reader;
        reader.SetContext(HEADER_TRACE_ID, kInboundTxid);
        reader.SetContext(HEADER_SPAN_ID, "555");
        reader.SetContext(HEADER_PARENT_SPAN_ID, "111");
        reader.SetContext(HEADER_PARENT_APP_NAME, "upstream-app");
        if (inbound_namespace) reader.SetContext(HEADER_PARENT_APP_NAMESPACE, *inbound_namespace);

        auto span = agent_->NewSpan("test-op", "/test/rpc", reader);
        ASSERT_TRUE(span->IsSampled());
        auto* impl = dynamic_cast<SpanImpl*>(span.get());
        ASSERT_NE(impl, nullptr);

        EXPECT_EQ(sampledAsContinue(), continued);
        EXPECT_EQ(span->GetTraceId() == kInboundTxid, continued);
        EXPECT_EQ(impl->getSpanData()->getParentSpanId(), continued ? 111 : -1);
        EXPECT_EQ(impl->getSpanData()->getParentAppName(), continued ? "upstream-app" : "")
            << "a restarted trace is a root and records no caller";
        span->EndSpan();
    }
};

TEST_F(TraceHeaderCombinationTest, ContinueRequiresAllThreeTraceHeaders) {
    for (const auto& row : kHeaderCombinations) {
        SCOPED_TRACE(std::string(row.name));
        drainStats();

        MockTraceContextReader reader;
        if (row.trace_id) reader.SetContext(HEADER_TRACE_ID, *row.trace_id);
        if (row.span_id) reader.SetContext(HEADER_SPAN_ID, *row.span_id);
        if (row.parent_span_id) reader.SetContext(HEADER_PARENT_SPAN_ID, *row.parent_span_id);

        auto span = agent_->NewSpan("test-op", "/test/rpc", reader);
        ASSERT_NE(span, nullptr);
        ASSERT_TRUE(span->IsSampled())
            << "every row is admitted by both samplers here, and none may be dropped";
        auto* impl = dynamic_cast<SpanImpl*>(span.get());
        ASSERT_NE(impl, nullptr);
        const auto& data = impl->getSpanData();

        // (a) which sampler ran
        EXPECT_EQ(sampledAsContinue(), row.continued);

        // (b) parent span id: a real value only on a continued trace
        // (c) transaction id: inherited only on a continued trace
        if (row.continued) {
            EXPECT_EQ(data->getParentSpanId(), 111);
            EXPECT_EQ(span->GetTraceId(), kInboundTxid);
        } else {
            EXPECT_EQ(data->getParentSpanId(), -1)
                << "a new transaction must not point at an upstream parent";
            EXPECT_FALSE(span->GetTraceId().empty());
            EXPECT_NE(span->GetTraceId(), kInboundTxid);
            EXPECT_EQ(span->GetTraceId().rfind(agent_->getAgentId(), 0), 0u)
                << "a new transaction id is minted by this agent";
            EXPECT_NE(span->GetSpanId(), 555)
                << "a new transaction must not adopt the upstream span id either";
        }
        // An id header that is present but does not parse is still a hop this
        // span attaches to: the span id is generated rather than left at 0.
        if (row.span_id == "555" && row.continued) {
            EXPECT_EQ(span->GetSpanId(), 555);
        } else if (row.continued) {
            EXPECT_NE(span->GetSpanId(), 0);
            EXPECT_NE(span->GetSpanId(), -1);
        }
        span->EndSpan();
    }
}

// The invariant this change exists to protect: the sampler that ran and the
// context that was extracted come off one decision, so no header combination
// can make them disagree. Asserted from the observed outcomes only — no
// expected value from the table is used.
TEST_F(TraceHeaderCombinationTest, SamplerChoiceAndExtractedContextNeverDisagree) {
    for (const auto& row : kHeaderCombinations) {
        SCOPED_TRACE(std::string(row.name));
        drainStats();

        MockTraceContextReader reader;
        if (row.trace_id) reader.SetContext(HEADER_TRACE_ID, *row.trace_id);
        if (row.span_id) reader.SetContext(HEADER_SPAN_ID, *row.span_id);
        if (row.parent_span_id) reader.SetContext(HEADER_PARENT_SPAN_ID, *row.parent_span_id);

        auto span = agent_->NewSpan("test-op", "/test/rpc", reader);
        ASSERT_TRUE(span->IsSampled());
        auto* impl = dynamic_cast<SpanImpl*>(span.get());
        ASSERT_NE(impl, nullptr);

        const bool sampled_as_continue = sampledAsContinue();
        const bool extracted_as_continue = span->GetTraceId() == kInboundTxid;
        EXPECT_EQ(sampled_as_continue, extracted_as_continue)
            << "the continue sampler was " << (sampled_as_continue ? "" : "not ")
            << "used, but the extracted context says otherwise";
        // The parent link follows the same decision, and only ever exists on a
        // continued trace.
        EXPECT_EQ(impl->getSpanData()->getParentSpanId() != -1, sampled_as_continue);
        span->EndSpan();
    }
}

// Round trip: what this agent injects on an outbound call is accepted as a
// continued trace by its own inbound decision — evidence that InjectContext
// really writes all three headers the rule now requires.
TEST_F(TraceHeaderCombinationTest, InjectedContextRoundTripsAsContinued) {
    class MapWriter final : public TraceContextWriter {
    public:
        void Set(std::string_view key, std::string_view value) override {
            headers[std::string(key)] = std::string(value);
        }
        std::map<std::string, std::string> headers;
    } writer;

    auto caller = agent_->NewSpan("caller-op", "/caller");
    ASSERT_TRUE(caller->IsSampled());
    auto event = caller->NewSpanEvent("outbound-call");
    ASSERT_NE(event, nullptr);
    event->InjectContext(writer);
    const auto caller_trace_id = caller->GetTraceId();
    const auto caller_span_id = caller->GetSpanId();
    caller->EndSpan();

    EXPECT_TRUE(writer.headers.count(std::string(HEADER_TRACE_ID)));
    EXPECT_TRUE(writer.headers.count(std::string(HEADER_SPAN_ID)));
    EXPECT_TRUE(writer.headers.count(std::string(HEADER_PARENT_SPAN_ID)));

    drainStats();
    auto callee = agent_->NewSpan("callee-op", "/callee", "", writer.headers);
    ASSERT_TRUE(callee->IsSampled());
    EXPECT_TRUE(sampledAsContinue()) << "the injected header set must continue the trace";
    EXPECT_EQ(callee->GetTraceId(), caller_trace_id);
    auto* impl = dynamic_cast<SpanImpl*>(callee.get());
    ASSERT_NE(impl, nullptr);
    EXPECT_EQ(impl->getSpanData()->getParentSpanId(), caller_span_id);
    callee->EndSpan();
}

// ========== Cluster namespace (Java's DefaultNameSpaceChecker) ==========

class ClusterNamespaceTest : public TraceHeaderCombinationTest {
protected:
    void SetUp() override {
        cfg_ = make_test_config();
        cfg_->stat.enable = false;
        cfg_->cluster_namespace_ = "ns-a";
        agent_ = make_test_agent(cfg_);
        wait_until_enabled();
        ASSERT_TRUE(agent_->Enable());
    }
};

TEST_F(ClusterNamespaceTest, InboundNamespaceMismatchStartsNewTrace) {
    expectNamespaceDecision("header absent (older peer)", std::nullopt, true);
    expectNamespaceDecision("same namespace", "ns-a", true);
    expectNamespaceDecision("other namespace", "ns-b", false);
    expectNamespaceDecision("empty namespace", std::string_view{""}, false);
}

TEST_F(ClusterNamespaceTest, InjectContextWritesConfiguredNamespace) {
    MockTraceContextWriter writer;
    auto span = agent_->NewSpan("caller-op", "/caller");
    auto event = span->NewSpanEvent("outbound-call");
    event->InjectContext(writer);
    span->EndSpan();
    ASSERT_TRUE(writer.Get(HEADER_PARENT_APP_NAMESPACE).has_value());
    EXPECT_EQ(writer.Get(HEADER_PARENT_APP_NAMESPACE).value(), "ns-a");
}

// Binding layers that build outbound headers themselves read the namespace
// from the snapshot, so it must match what InjectContext() writes.
TEST_F(ClusterNamespaceTest, ConfigSnapshotCarriesClusterNamespace) {
    EXPECT_EQ(agent_->GetConfigSnapshot().cluster_namespace, "ns-a");
    auto span = agent_->NewSpan("caller-op", "/caller");
    EXPECT_EQ(span->GetConfigSnapshot().cluster_namespace, "ns-a");
    span->EndSpan();
}

TEST_F(AgentImplTest, ConfigSnapshotClusterNamespaceEmptyWhenUnset) {
    EXPECT_TRUE(agent_->GetConfigSnapshot().cluster_namespace.empty());
}

// No ClusterNamespace configured: the inbound one is not checked, as Java's
// BypassNameSpaceChecker does.
TEST_F(TraceHeaderCombinationTest, InboundNamespaceIgnoredWithoutClusterNamespace) {
    expectNamespaceDecision("other namespace", "ns-b", true);
}

TEST_F(AgentImplTest, RecordSpanDoesNotCrash) {
    auto span_data = make_test_span_data_ptr(*agent_, "test-op");
    auto span_chunk = std::make_unique<SpanChunk>(span_data, true);
    agent_->recordSpan(std::move(span_chunk));
}

TEST_F(AgentImplTest, RecordStatsDoesNotCrash) {
    agent_->recordStats(AGENT_STATS);
    agent_->recordStats(URL_STATS);
}

TEST_F(AgentImplTest, CacheApiReturnsNonZeroId) {
    int32_t id = agent_->cacheApi("com.example.Api", 100);
    EXPECT_NE(id, 0);
}

TEST_F(AgentImplTest, CacheApiReturnsSameIdForSameKey) {
    int32_t id1 = agent_->cacheApi("com.example.Api", 100);
    int32_t id2 = agent_->cacheApi("com.example.Api", 100);
    EXPECT_EQ(id1, id2);
}

TEST_F(AgentImplTest, CacheApiReturnsDifferentIdForDifferentKeys) {
    int32_t id1 = agent_->cacheApi("com.example.Api1", 100);
    int32_t id2 = agent_->cacheApi("com.example.Api2", 100);
    EXPECT_NE(id1, id2);
}

TEST_F(AgentImplTest, CacheApiReturnsDifferentIdForDifferentTypes) {
    int32_t id1 = agent_->cacheApi("com.example.Api", 100);
    int32_t id2 = agent_->cacheApi("com.example.Api", 200);
    EXPECT_NE(id1, id2);
}

// Past kMaxApiNameLength a name is cached, keyed and queued abbreviated, so no
// cache slot keeps more than the cap. Names sharing the kept prefix and their
// length share an id; the queued item's copy still evicts the entry.
TEST_F(AgentImplTest, CacheApiKeysAnOverlongNameByItsAbbreviation) {
    const std::string prefix(kMaxApiNameLength, 'a');
    const auto long_x = prefix + std::string(500, 'x');
    const auto long_y = prefix + std::string(500, 'y');
    const auto id = agent_->cacheApi(long_x, 100);
    ASSERT_GT(id, 0);
    EXPECT_EQ(agent_->cacheApi(long_y, 100), id) << "only the kept prefix and the length key the cache";
    EXPECT_NE(agent_->cacheApi(prefix + "x", 100), agent_->cacheApi(prefix + "xx", 100))
        << "different lengths stay apart";

    agent_->removeCacheApi(ApiMeta{id, 100, abbreviateString(long_x, kMaxApiNameLength)});
    EXPECT_NE(agent_->cacheApi(long_x, 100), id) << "the abbreviated copy evicts the entry it keyed";
}

// The error cache keys by the abbreviated name StringMeta transmits and evicts
// by (error_key_), so a long error name keeps at most kMaxErrorStringLength.
TEST_F(AgentImplTest, CacheErrorKeysAnOverlongNameByItsAbbreviation) {
    const std::string prefix(kMaxErrorStringLength, 'E');
    const auto id = agent_->cacheError(prefix + std::string(100, 'x'));
    ASSERT_GT(id, 0);
    EXPECT_EQ(agent_->cacheError(prefix + std::string(100, 'y')), id);

    agent_->removeCacheError(StringMeta{id, prefix + std::string(100, 'x'), STRING_META_ERROR});
    EXPECT_NE(agent_->cacheError(prefix + std::string(100, 'x')), id)
        << "the queued item's key must evict the entry the name was cached under";
}

TEST_F(AgentImplTest, CacheErrorReturnsNonZeroId) {
    int32_t id = agent_->cacheError("TestError");
    EXPECT_NE(id, 0);
}

TEST_F(AgentImplTest, CacheErrorReturnsSameIdForSameKey) {
    int32_t id1 = agent_->cacheError("TestError");
    int32_t id2 = agent_->cacheError("TestError");
    EXPECT_EQ(id1, id2);
}

TEST_F(AgentImplTest, CacheSqlReturnsNonZeroId) {
    int32_t id = agent_->cacheSql("SELECT * FROM test");
    EXPECT_NE(id, 0);
}

TEST_F(AgentImplTest, CacheSqlReturnsSameIdForSameQuery) {
    int32_t id1 = agent_->cacheSql("SELECT 1");
    int32_t id2 = agent_->cacheSql("SELECT 1");
    EXPECT_EQ(id1, id2);
}

TEST_F(AgentImplTest, PrepareSqlCachesCompleteRawResult) {
    constexpr std::string_view raw_sql =
        "SELECT * FROM users WHERE id = 42 AND state = 'READY'";

    auto first = agent_->prepareSql(raw_sql, SqlMetaMode::Id);
    auto second = agent_->prepareSql(raw_sql, SqlMetaMode::Id);

    ASSERT_TRUE(first.has_value());
    ASSERT_TRUE(second.has_value());
    ASSERT_NE(first->sql, nullptr);
    EXPECT_EQ(first->sql, second->sql);
    EXPECT_EQ(first->sql->parameters, "42,READY");
    EXPECT_GT(std::get<int32_t>(first->identity), 0);
}

// C-3: the 1 MiB cap is re-measured on the normalized text. A statement
// under the cap whose literals become longer placeholders ("1" -> "0#", then
// "10#", "100#"...) grows past it and is dropped whole, never cached or
// published — the normalized text is the cache key and the queued metadata.
TEST_F(AgentImplTest, PrepareSqlDropsStatementWhoseNormalizedFormExceedsCap) {
    std::string dense = "SELECT ";
    dense.reserve(kMaxNormalizedSqlLength);
    while (dense.size() + 2 < kMaxNormalizedSqlLength) {
        dense += "1,";
    }
    dense.back() = ' ';
    ASSERT_LE(dense.size(), kMaxNormalizedSqlLength) << "the raw input is within the cap";

    EXPECT_FALSE(agent_->prepareSql(dense, SqlMetaMode::Id).has_value())
        << "the normalized form is over the cap and must be dropped";
    EXPECT_FALSE(agent_->prepareSql(dense, SqlMetaMode::Uid).has_value());

    EXPECT_TRUE(agent_->prepareSql("SELECT 1", SqlMetaMode::Id).has_value())
        << "an ordinary statement is unaffected";
}

TEST_F(AgentImplTest, PrepareSqlSkipsRawCacheWhenDisabled) {
    auto config = std::make_shared<Config>(*agent_->getConfig());
    config->sql.enable_raw_sql_cache = false;
    agent_->reloadConfig(config);

    constexpr std::string_view raw_sql =
        "SELECT * FROM users WHERE id = 42 AND state = 'READY'";
    auto first = agent_->prepareSql(raw_sql, SqlMetaMode::Id);
    auto second = agent_->prepareSql(raw_sql, SqlMetaMode::Id);

    ASSERT_TRUE(first.has_value());
    ASSERT_TRUE(second.has_value());
    ASSERT_NE(first->sql, nullptr);
    ASSERT_NE(second->sql, nullptr);
    EXPECT_NE(first->sql, second->sql);
    EXPECT_EQ(first->sql->parameters, second->sql->parameters);
    EXPECT_EQ(std::get<int32_t>(first->identity),
              std::get<int32_t>(second->identity));
}

TEST_F(AgentImplTest, PrepareSqlRawVariantsShareCanonicalIdentity) {
    auto first = agent_->prepareSql(
        "SELECT * FROM users WHERE id = 41", SqlMetaMode::Id);
    auto second = agent_->prepareSql(
        "SELECT * FROM users WHERE id = 42", SqlMetaMode::Id);

    ASSERT_TRUE(first.has_value());
    ASSERT_TRUE(second.has_value());
    EXPECT_NE(first->sql, second->sql);
    EXPECT_EQ(std::get<int32_t>(first->identity),
              std::get<int32_t>(second->identity));
    EXPECT_EQ(first->sql->parameters, "41");
    EXPECT_EQ(second->sql->parameters, "42");
}

// A failed metadata send must re-register the id on the next use. The raw
// entry itself holds no id, so it survives: only the normalization is cached
// there, and re-normalizing is exactly the work the cache exists to avoid.
TEST_F(AgentImplTest, PrepareSqlMetadataFailureRefreshesIdAndKeepsRawEntry) {
    constexpr std::string_view raw_sql = "SELECT * FROM users WHERE id = 42";
    auto first = agent_->prepareSql(raw_sql, SqlMetaMode::Id);
    ASSERT_TRUE(first.has_value());
    ASSERT_NE(first->sql, nullptr);
    const auto first_id = std::get<int32_t>(first->identity);

    agent_->removeCacheSql(StringMeta{
        first_id, "SELECT * FROM users WHERE id = 0#", STRING_META_SQL});
    auto reloaded = agent_->prepareSql(raw_sql, SqlMetaMode::Id);

    ASSERT_TRUE(reloaded.has_value());
    ASSERT_NE(reloaded->sql, nullptr);
    EXPECT_EQ(first->sql, reloaded->sql) << "the cached normalization must survive";
    EXPECT_NE(first_id, std::get<int32_t>(reloaded->identity));
}

TEST_F(AgentImplTest, PrepareSqlMetadataFailureLeavesUnrelatedRawEntriesIntact) {
    auto failing = agent_->prepareSql(
        "SELECT * FROM users WHERE id = 42", SqlMetaMode::Id);
    auto other = agent_->prepareSql(
        "SELECT * FROM orders WHERE id = 7", SqlMetaMode::Id);
    ASSERT_TRUE(failing.has_value());
    ASSERT_TRUE(other.has_value());
    const auto other_id = std::get<int32_t>(other->identity);

    agent_->removeCacheSql(StringMeta{std::get<int32_t>(failing->identity),
                                      "SELECT * FROM users WHERE id = 0#",
                                      STRING_META_SQL});

    auto other_again = agent_->prepareSql(
        "SELECT * FROM orders WHERE id = 7", SqlMetaMode::Id);
    ASSERT_TRUE(other_again.has_value());
    EXPECT_EQ(other->sql, other_again->sql);
    EXPECT_EQ(other_id, std::get<int32_t>(other_again->identity));
}

// The queued StringMeta abbreviates its transmitted copy of an oversize SQL,
// but the cache keyed the whole statement (by its SqlUid): the release must
// evict by the uncut statement's key, or the failed id would stay cached and
// never be re-registered.
TEST_F(AgentImplTest, RemoveCacheSqlEvictsAnOversizeStatementByItsUncutKey) {
    const std::string long_sql(70000, 'a');
    const auto sql_id = agent_->cacheSql(long_sql);
    ASSERT_GT(sql_id, 0);
    ASSERT_EQ(sql_id, agent_->cacheSql(long_sql));

    const StringMeta queued(sql_id, long_sql, STRING_META_SQL);
    ASSERT_LT(queued.str_val_.size(), long_sql.size());
    agent_->removeCacheSql(queued);

    EXPECT_NE(sql_id, agent_->cacheSql(long_sql))
        << "the entry was evicted, so the statement gets a fresh id";
}

// A release lands after retries, a retry delay, or a queue drop — by then the
// entry may have been evicted and re-registered under a healthy id. Releasing
// that one would burn a fresh id and re-publish for nothing.
TEST_F(AgentImplTest, RemoveCacheIgnoresReleaseCarryingAStaleId) {
    const auto sql_id = agent_->cacheSql("SELECT 1");
    const auto error_id = agent_->cacheError("BoomError");
    const auto api_id = agent_->cacheApi("GET /users", 1000);
    ASSERT_GT(sql_id, 0);

    agent_->removeCacheSql(StringMeta{sql_id + 1000, "SELECT 1", STRING_META_SQL});
    agent_->removeCacheError(StringMeta{error_id + 1000, "BoomError", STRING_META_ERROR});
    agent_->removeCacheApi(ApiMeta{api_id + 1000, 1000, "GET /users"});

    EXPECT_EQ(sql_id, agent_->cacheSql("SELECT 1"));
    EXPECT_EQ(error_id, agent_->cacheError("BoomError"));
    EXPECT_EQ(api_id, agent_->cacheApi("GET /users", 1000));
}

// The raw cache is shared by both modes; only the identity namespaces differ.
// Invalidating the UID must not disturb the id path or the shared entry.
TEST_F(AgentImplTest, PrepareSqlKeepsIdAndUidNamespacesIndependent) {
    constexpr std::string_view raw_sql = "SELECT * FROM users WHERE id = 42";
    auto id_entry = agent_->prepareSql(raw_sql, SqlMetaMode::Id);
    auto uid_entry = agent_->prepareSql(raw_sql, SqlMetaMode::Uid);

    ASSERT_TRUE(id_entry.has_value());
    ASSERT_TRUE(uid_entry.has_value());
    EXPECT_EQ(id_entry->sql, uid_entry->sql)
        << "the normalization is mode-independent and cached once";
    EXPECT_TRUE(std::holds_alternative<int32_t>(id_entry->identity));
    EXPECT_TRUE(std::holds_alternative<SqlUid>(uid_entry->identity));

    const auto uid = std::get<SqlUid>(uid_entry->identity);
    agent_->removeCacheSqlUid(SqlUidMeta{uid, "SELECT * FROM users WHERE id = 0#"});
    auto reloaded_uid = agent_->prepareSql(raw_sql, SqlMetaMode::Uid);

    ASSERT_TRUE(reloaded_uid.has_value());
    EXPECT_EQ(uid_entry->sql, reloaded_uid->sql);
    EXPECT_EQ(uid, std::get<SqlUid>(reloaded_uid->identity))
        << "a UID is a content hash, so re-registration reuses it";
    auto id_hit = agent_->prepareSql(raw_sql, SqlMetaMode::Id);
    ASSERT_TRUE(id_hit.has_value());
    EXPECT_EQ(id_entry->sql, id_hit->sql);
}

// A raw statement is normalized once no matter how the mode alternates: the
// raw cache holds the mode-independent normalization and is shared, so the
// second mode hits the entry the first one populated instead of recomputing
// (and storing) it a second time. Pointer identity of the immutable
// PreparedSql is the observable proof of a single normalization.
TEST_F(AgentImplTest, PrepareSqlNormalizesOnceAcrossAlternatingModes) {
    constexpr std::string_view raw_sql =
        "SELECT * FROM orders WHERE customer_id = 7 AND status = 'PAID'";

    auto id_first = agent_->prepareSql(raw_sql, SqlMetaMode::Id);
    auto uid_first = agent_->prepareSql(raw_sql, SqlMetaMode::Uid);
    auto id_second = agent_->prepareSql(raw_sql, SqlMetaMode::Id);
    auto uid_second = agent_->prepareSql(raw_sql, SqlMetaMode::Uid);

    ASSERT_TRUE(id_first.has_value());
    ASSERT_TRUE(uid_first.has_value());
    ASSERT_TRUE(id_second.has_value());
    ASSERT_TRUE(uid_second.has_value());
    ASSERT_NE(id_first->sql, nullptr);
    EXPECT_EQ(id_first->sql, uid_first->sql);
    EXPECT_EQ(id_first->sql, id_second->sql);
    EXPECT_EQ(id_first->sql, uid_second->sql);
    EXPECT_EQ(id_first->sql->parameters, "7,PAID");
    EXPECT_TRUE(std::holds_alternative<int32_t>(id_first->identity));
    EXPECT_TRUE(std::holds_alternative<SqlUid>(uid_first->identity));
    EXPECT_EQ(id_first->identity, id_second->identity);
    EXPECT_EQ(uid_first->identity, uid_second->identity);
}

// Sql.CacheLengthLimit must reach the SQL caches the ctor builds: a statement
// at or above it is prepared afresh on every use (a new PreparedSql instead of
// the shared cached one) so the caches cannot be pinned by one huge statement.
// The identity stays stable, because it is derived from the normalized text.
TEST_F(AgentImplTest, PrepareSqlLongStatementBypassesRawCache) {
    const std::string raw_sql =
        "SELECT * FROM users WHERE name = '" + std::string(3000, 'x') + "'";

    for (const auto mode : {SqlMetaMode::Id, SqlMetaMode::Uid}) {
        auto first = agent_->prepareSql(raw_sql, mode);
        auto second = agent_->prepareSql(raw_sql, mode);

        ASSERT_TRUE(first.has_value());
        ASSERT_TRUE(second.has_value());
        ASSERT_NE(first->sql, nullptr);
        ASSERT_NE(second->sql, nullptr);
        EXPECT_NE(first->sql, second->sql) << "the raw entry must not have been cached";
        EXPECT_EQ(first->identity, second->identity);
    }
}

// A limit small enough to catch ordinary statements proves the value comes
// from the config and is not the hardcoded default.
TEST_F(AgentImplTest, PrepareSqlHonoursConfiguredCacheLengthLimit) {
    auto cfg = make_test_config();
    cfg->sql.cache_length_limit = 8;
    auto agent = make_test_agent(cfg);
    wait_agent_enabled(agent, 3000);

    constexpr std::string_view raw_sql = "SELECT * FROM users WHERE id = 42";
    auto first = agent->prepareSql(raw_sql, SqlMetaMode::Id);
    auto second = agent->prepareSql(raw_sql, SqlMetaMode::Id);

    ASSERT_TRUE(first.has_value());
    ASSERT_TRUE(second.has_value());
    EXPECT_NE(first->sql, second->sql);
    agent->Shutdown();
}

TEST_F(AgentImplTest, PrepareSqlUidCoversNormalizedSqlPastMetadataCap) {
    const std::string wide_projection(70000, 'a');
    const std::string raw_sql =
        "SELECT " + wide_projection + " FROM t WHERE id = 7";
    const std::string normalized =
        "SELECT " + wide_projection + " FROM t WHERE id = 0#";
    ASSERT_GT(normalized.length(), kMaxSqlMetaLength);

    auto prepared = agent_->prepareSql(raw_sql, SqlMetaMode::Uid);

    ASSERT_TRUE(prepared.has_value());
    ASSERT_NE(prepared->sql, nullptr);
    EXPECT_EQ(std::get<SqlUid>(prepared->identity),
              generate_sql_uid(normalized));
    EXPECT_EQ(prepared->sql->parameters, "7");
}

// A statement past Sql.CacheLengthLimit misses the uid cache on every use, so
// the meta it enqueues each time must not carry the whole text; and releasing
// such a meta (retry exhaustion) has nothing to evict, so it must leave the
// cached entries alone. A cached statement's release still evicts its entry.
TEST_F(AgentImplTest, RemoveCacheSqlUidHandlesBypassedAndCachedStatements) {
    const std::string long_sql = "SELECT " + std::string(70000, 'a') + " FROM t";
    constexpr std::string_view short_sql = "SELECT 1 FROM t";

    const auto long_uid = agent_->cacheSqlUid(long_sql);
    const auto short_uid = agent_->cacheSqlUid(short_sql);
    ASSERT_TRUE(long_uid.has_value());
    ASSERT_TRUE(short_uid.has_value());

    // What cacheSqlUid enqueued for the bypassed statement.
    const SqlUidMeta bypassed(*long_uid, long_sql, /*cached=*/false);
    EXPECT_LE(bypassed.sql_.size(), kMaxSqlMetaLength + 16);
    EXPECT_TRUE(bypassed.cache_key_.empty());
    EXPECT_FALSE(bypassed.cached_);
    agent_->removeCacheSqlUid(bypassed);
    EXPECT_EQ(*long_uid, *agent_->cacheSqlUid(long_sql));
    EXPECT_EQ(*short_uid, *agent_->cacheSqlUid(short_sql));

    // The cached statement's meta keeps its key, and its release evicts.
    const SqlUidMeta cached(*short_uid, short_sql);
    EXPECT_EQ(cached.cache_key_, short_sql);
    EXPECT_TRUE(cached.cached_);
    agent_->removeCacheSqlUid(cached);
    EXPECT_EQ(*short_uid, *agent_->cacheSqlUid(short_sql))
        << "re-registration reuses the content-hash UID";
}

TEST_F(AgentImplTest, PrepareSqlReturnsNulloptWhenAgentDisabled) {
    // Shutdown() clears enabled_; prepareSql must then short-circuit to nullopt
    // for both namespaces instead of normalizing or touching the caches.
    agent_->Shutdown();
    ASSERT_FALSE(agent_->Enable());

    EXPECT_FALSE(
        agent_->prepareSql("SELECT * FROM users WHERE id = 42", SqlMetaMode::Id)
            .has_value());
    EXPECT_FALSE(
        agent_->prepareSql("SELECT * FROM users WHERE id = 42", SqlMetaMode::Uid)
            .has_value());
}

TEST_F(AgentImplTest, CacheSqlUidReturnsNonEmpty) {
    auto uid = agent_->cacheSqlUid("SELECT 1");
    ASSERT_TRUE(uid.has_value());
    EXPECT_EQ(uid->size(), 16u);
}

// cacheSqlUid returns std::optional and yields nullopt when the agent is disabled
// (guarded before touching the cache). SpanEvent recording gates the SQL-UID
// annotation on this optional, so a disabled agent must not hand out a UID that
// would produce an annotation referencing metadata that was never sent.
TEST_F(AgentImplTest, CacheSqlUidReturnsNulloptWhenDisabled) {
    ASSERT_TRUE(agent_->cacheSqlUid("SELECT 1").has_value()) << "enabled agent returns a UID";

    agent_->Shutdown();
    ASSERT_FALSE(agent_->Enable());
    EXPECT_FALSE(agent_->cacheSqlUid("SELECT 1").has_value())
        << "a disabled agent must return nullopt, not a UID";
}

TEST_F(AgentImplTest, ShutdownDisablesAgent) {
    EXPECT_TRUE(agent_->Enable());
    agent_->Shutdown();
    EXPECT_FALSE(agent_->Enable());
}

TEST_F(AgentImplTest, ShutdownIsIdempotent) {
    agent_->Shutdown();
    agent_->Shutdown();
    EXPECT_FALSE(agent_->Enable());
}

TEST_F(AgentImplTest, NewSpanAfterShutdownReturnsNoop) {
    agent_->Shutdown();
    auto span = agent_->NewSpan("test-op", "/test/rpc");
    ASSERT_NE(span, nullptr);
    // After shutdown, span should be a noop — calling methods should not crash
    span->SetEndPoint("ep");
    span->SetRemoteAddress("1.2.3.4");
    span->EndSpan();
}

TEST_F(AgentImplTest, CacheApiAfterShutdownReturnsZero) {
    agent_->Shutdown();
    int32_t id = agent_->cacheApi("com.example.Api", 100);
    EXPECT_EQ(id, 0);
}

TEST_F(AgentImplTest, CacheErrorAfterShutdownReturnsZero) {
    agent_->Shutdown();
    int32_t id = agent_->cacheError("TestError");
    EXPECT_EQ(id, 0);
}

TEST_F(AgentImplTest, CacheSqlAfterShutdownReturnsZero) {
    agent_->Shutdown();
    int32_t id = agent_->cacheSql("SELECT 1");
    EXPECT_EQ(id, 0);
}

TEST_F(AgentImplTest, RecordSpanAfterShutdownDoesNotCrash) {
    agent_->Shutdown();
    auto span_data = make_test_span_data_ptr(*agent_, "test-op");
    auto span_chunk = std::make_unique<SpanChunk>(span_data, true);
    agent_->recordSpan(std::move(span_chunk));
}

TEST_F(AgentImplTest, RecordStatsAfterShutdownDoesNotCrash) {
    agent_->Shutdown();
    agent_->recordStats(AGENT_STATS);
}

TEST_F(AgentImplTest, IsExitingReflectsShutdown) {
    EXPECT_FALSE(agent_->isExiting());
    agent_->Shutdown();
    EXPECT_TRUE(agent_->isExiting());
}

// --- Terminal-shutdown contract ---
//
// Shutdown() cannot be undone: shutting_down_ is never cleared, so Start()
// refuses for the rest of the process. Hosts that stop and resume tracing must
// build a fresh agent instead of restarting this one (see Agent::Start() /
// Agent::Shutdown() in pinpoint/tracer.h). These pin that contract so a future
// change cannot silently turn a rejected restart into a half-started agent.

TEST_F(AgentImplTest, StartAfterShutdownIsRefused) {
    agent_->Shutdown();
    ASSERT_TRUE(agent_->isExiting());

    EXPECT_NO_THROW(agent_->Start());

    // Give a wrongly-accepted Start() the same window the fixture allows a
    // real one, so the assertion below cannot pass merely by being too early.
    wait_until_enabled(500);
    EXPECT_FALSE(agent_->Enable())
        << "a shut-down agent must stay offline; it cannot be restarted";
    EXPECT_TRUE(agent_->isExiting());
}

TEST_F(AgentImplTest, StartAfterShutdownKeepsServingNoopSpans) {
    agent_->Shutdown();
    agent_->Start();
    wait_until_enabled(500);

    // The application keeps working against the dead agent: every span is the
    // shared noop singleton and recording through it is inert, not a crash.
    for (int i = 0; i < 3; ++i) {
        auto span = agent_->NewSpan("post-restart", "/post-restart");
        ASSERT_NE(span, nullptr);
        EXPECT_EQ(span, noopSpan());
        EXPECT_FALSE(span->IsSampled());
        span->SetStatusCode(200);
        auto* event = span->NewSpanEvent("work");
        ASSERT_NE(event, nullptr);
        event->EndEvent();
        span->EndSpan();
    }
    EXPECT_EQ(agent_->cacheApi("com.example.Api", 100), 0);
}

TEST_F(AgentImplTest, RepeatedShutdownStartSequencesStayRefused) {
    // A host looping "stop then start" must not accumulate half-started state
    // (re-spawned workers over live handles would terminate the process).
    for (int cycle = 0; cycle < 3; ++cycle) {
        EXPECT_NO_THROW({
            agent_->Shutdown();
            agent_->Start();
        }) << "cycle " << cycle;
        EXPECT_FALSE(agent_->Enable()) << "cycle " << cycle;
    }
}


TEST_F(AgentImplTest, DtorAfterImplicitShutdownDoesNotThrow) {
    // The fixture's TearDown calls Shutdown(); take a separately-scoped
    // agent that is deliberately destroyed without an explicit Shutdown.
    EXPECT_NO_THROW({
        auto agent = make_test_agent(make_test_config());
        wait_agent_enabled(agent);
        // Deliberately do NOT call Shutdown() — dtor must clean up safely.
    });
}

TEST_F(AgentImplTest, DtorAfterExplicitShutdownDoesNotThrow) {
    EXPECT_NO_THROW({
        auto agent = make_test_agent(make_test_config());
        wait_agent_enabled(agent);
        agent->Shutdown();
        agent.reset();  // dtor — must not throw
    });
}

namespace {

// A GrpcAgent whose registration fails until the test lets it through — the
// mock stand-in for a collector rejecting AgentInfo (PResult.success=false).
class RefusingRegisterGrpcAgent : public TestableGrpcAgent {
public:
    explicit RefusingRegisterGrpcAgent(std::shared_ptr<const Config> config)
        : TestableGrpcAgent(std::move(config)) {}

    GrpcRequestStatus registerAgent() override {
        ++calls_;
        return accept_ ? SEND_OK : SEND_FAIL;
    }

    void accept() { accept_ = true; }
    int calls() const { return calls_; }

private:
    std::atomic<bool> accept_{false};
    std::atomic<int> calls_{0};
};

}  // namespace

TEST(AgentRegistrationGateTest, StaysDisabledUntilRegistrationSucceeds) {
    auto cfg = make_test_config();
    cfg->collector.agent_info.send_retry_interval_ms = 10;

    auto refusing_owner = std::make_unique<RefusingRegisterGrpcAgent>(cfg);
    auto* refusing = refusing_owner.get();
    refusing->injectMockStubs();
    auto clients = make_testable_grpc_clients(cfg);
    auto agent = AgentImpl::createShared(
        cfg, std::move(refusing_owner), std::move(clients.metadata),
        std::move(clients.span), std::move(clients.stats));
    agent->Start();

    // Retried, still refused: no worker start, no enablement.
    ASSERT_TRUE(wait_for_condition([&] { return refusing->calls() >= 2; }, std::chrono::seconds(3)));
    EXPECT_FALSE(agent->Enable())
        << "a refused registration must not enable the agent";
    EXPECT_FALSE(agent->NewSpan("op", "/rpc")->IsSampled())
        << "tracing must stay off while registration is refused";

    refusing->accept();
    EXPECT_TRUE(wait_for_condition([&] { return agent->Enable(); }, std::chrono::seconds(3)))
        << "the agent must come up once the collector accepts the registration";

    agent->Shutdown();
}

TEST_F(AgentImplTest, DoubleShutdownIsNoOp) {
    auto agent = make_test_agent(make_test_config());
    wait_agent_enabled(agent);
    EXPECT_NO_THROW({
        agent->Shutdown();
        agent->Shutdown();  // must not throw, must not deadlock
    });
    EXPECT_FALSE(agent->Enable());
}

TEST_F(AgentImplTest, DtorBeforeInitCompletesDoesNotThrow) {
    // Construct and immediately destroy without waiting for init_thread_
    // to finish — exercises the "enabled_ was never set" cleanup path
    // that the old dtor's `if (enabled_) Shutdown()` guard skipped.
    EXPECT_NO_THROW({
        auto agent = make_test_agent(make_test_config());
        // No wait_agent_enabled — destroy while init may still be racing.
    });
}

// --- Shutdown deadline ---
//
// Stop signals are best-effort against a wedged RPC (gRPC TryCancel gives no
// completion bound), so the blocking teardown runs under a hard deadline:
// Shutdown() must return once it expires, handing the joins to a background
// reaper that keeps the agent alive until the straggler actually finishes.

namespace {

// A GrpcAgent whose registration wedges the init thread until released,
// ignoring every stop signal — the mock equivalent of an RPC that never
// honors cancellation. Its destruction is observable through a flag that
// outlives the agent, so tests can watch a deferred destroy complete.
class WedgedRegisterGrpcAgent : public TestableGrpcAgent {
public:
    explicit WedgedRegisterGrpcAgent(std::shared_ptr<const Config> config)
        : TestableGrpcAgent(std::move(config)) {}

    ~WedgedRegisterGrpcAgent() override { destroyed_->store(true); }

    GrpcRequestStatus registerAgent() override {
        std::unique_lock<std::mutex> lock(m_);
        wedged_ = true;
        cv_.notify_all();
        cv_.wait(lock, [this] { return released_; });
        return SEND_FAIL;
    }

    void waitUntilWedged() {
        std::unique_lock<std::mutex> lock(m_);
        cv_.wait(lock, [this] { return wedged_; });
    }

    void release() {
        // Keep the condition variable protected until notification returns.
        // Once the waiter observes released_, the teardown reaper may join it
        // and destroy this mock immediately; notifying after unlocking would
        // therefore race with condition_variable destruction under TSan.
        std::lock_guard<std::mutex> lock(m_);
        released_ = true;
        cv_.notify_all();
    }

    std::shared_ptr<std::atomic<bool>> destroyedFlag() const { return destroyed_; }

private:
    std::mutex m_;
    std::condition_variable cv_;
    bool wedged_{false};
    bool released_{false};
    std::shared_ptr<std::atomic<bool>> destroyed_ =
        std::make_shared<std::atomic<bool>>(false);
};

// Builds a shared agent (production factory) whose init thread wedges in
// registration; returns the agent and the wedged client (owned by the agent).
std::shared_ptr<AgentImpl> make_wedged_agent(const std::shared_ptr<Config>& cfg,
                                             WedgedRegisterGrpcAgent** wedged_out) {
    auto wedged_owner = std::make_unique<WedgedRegisterGrpcAgent>(cfg);
    *wedged_out = wedged_owner.get();
    (*wedged_out)->injectMockStubs();
    auto grpc_metadata = std::make_unique<TestableGrpcMetadata>(cfg);
    auto grpc_span = std::make_unique<TestableGrpcSpan>(cfg);
    auto grpc_stat = std::make_unique<TestableGrpcStats>(cfg);
    grpc_metadata->injectMockStubs();
    grpc_span->injectMockStubs();
    grpc_stat->injectMockStubs();

    auto agent = AgentImpl::createShared(
        cfg, std::move(wedged_owner), std::move(grpc_metadata),
        std::move(grpc_span), std::move(grpc_stat));
    agent->Start();
    (*wedged_out)->waitUntilWedged();
    return agent;
}

// Restores the production deadline no matter how the test exits.
struct ShutdownDeadlineGuard {
    explicit ShutdownDeadlineGuard(std::chrono::milliseconds deadline) {
        set_agent_shutdown_deadline(deadline);
    }
    ~ShutdownDeadlineGuard() {
        set_agent_shutdown_deadline(std::chrono::milliseconds(0));
    }
};

}  // namespace

TEST(AgentShutdownDeadlineTest, ShutdownReturnsByDeadlineWithWedgedWorker) {
    ShutdownDeadlineGuard deadline_guard(std::chrono::milliseconds(200));

    WedgedRegisterGrpcAgent* wedged = nullptr;
    auto agent = make_wedged_agent(make_test_config(), &wedged);

    const auto start = std::chrono::steady_clock::now();
    agent->Shutdown();
    const auto elapsed = std::chrono::steady_clock::now() - start;
    EXPECT_LT(elapsed, std::chrono::seconds(2))
        << "Shutdown() must return by the deadline even with a wedged worker";

    // The deadline reaper must keep the agent alive while the wedged worker
    // still dereferences it. `wedged` stays valid through the keep-alive:
    // the reaper cannot finish (and release the agent) before release().
    std::weak_ptr<AgentImpl> weak = agent;
    agent.reset();
    EXPECT_FALSE(weak.expired())
        << "the reaper must hold the agent alive while a worker still runs";

    // ...and release it once the straggler finishes.
    wedged->release();
    EXPECT_TRUE(wait_for_condition([&] { return weak.expired(); }, std::chrono::seconds(5)))
        << "the reaper must release the agent once the wedged worker finishes";
}

// An agent no shared_ptr owns cannot hand a straggling worker a keep-alive, so
// past the deadline Shutdown() waits for the workers instead of detaching
// them, and says so with the names of what is still running. The same holds
// for an agent destroyed without Shutdown(): it is no longer shared-owned.
TEST(AgentShutdownDeadlineTest, ShutdownOfAnAgentNotSharedOwnedWaitsForItsWorkers) {
    ShutdownDeadlineGuard deadline_guard(std::chrono::milliseconds(50));
    const auto cfg = make_test_config();

    auto wedged_owner = std::make_unique<WedgedRegisterGrpcAgent>(cfg);
    auto* wedged = wedged_owner.get();
    wedged->injectMockStubs();
    auto grpc_metadata = std::make_unique<TestableGrpcMetadata>(cfg);
    auto grpc_span = std::make_unique<TestableGrpcSpan>(cfg);
    auto grpc_stat = std::make_unique<TestableGrpcStats>(cfg);
    grpc_metadata->injectMockStubs();
    grpc_span->injectMockStubs();
    grpc_stat->injectMockStubs();
    auto agent = std::make_unique<AgentImpl>(cfg, std::move(wedged_owner), std::move(grpc_metadata),
                                             std::move(grpc_span), std::move(grpc_stat));
    agent->Start();
    wedged->waitUntilWedged();

    // The warning is logged on this thread right before the unbounded join:
    // releasing the wedged worker from the sink lets that join finish.
    std::atomic<int> warnings{0};
    std::string warning;
    Logger::getInstance().setSink([&](const char*, const char* message) {
        if (std::string_view(message).find("not shared-owned") != std::string_view::npos) {
            warning = message;
            warnings.fetch_add(1);
            wedged->release();
        }
    });
    agent->Shutdown();
    Logger::getInstance().setSink({});

    EXPECT_EQ(warnings.load(), 1) << "the wait past the deadline must be reported once";
    EXPECT_NE(warning.find("still running: "), std::string::npos) << warning;
    EXPECT_TRUE(agent->isExiting());
}

TEST(AgentShutdownDeadlineTest, LogSinkCanShutdownWhileStatsStreamIsLocked) {
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    ASSERT_EXIT({
        // Bound a regression that would otherwise deadlock the test process.
        alarm(3);
        ShutdownDeadlineGuard deadline_guard(std::chrono::milliseconds(30));
        class LockedStats : public GrpcStats {
        public:
            using GrpcStats::GrpcStats;
            void consumeToken() {
                std::lock_guard<std::mutex> lock(stream_mutex_);
                next_write();
            }
        };
        auto cfg = make_test_config();
        auto stats = std::make_unique<LockedStats>(cfg);
        auto* stats_ptr = stats.get();
        auto agent = AgentImpl::createShared(
            cfg, std::make_unique<GrpcAgent>(cfg), std::make_unique<GrpcMetadata>(cfg),
            std::make_unique<GrpcSpan>(cfg), std::move(stats));
        stats_ptr->setAgentService(agent.get());
        bool shutdown_called = false;
        Logger::getInstance().setLogLevel("debug");
        Logger::getInstance().setSink([&](const char*, const char* message) {
            if (std::string_view(message).find("no completed url stat tick") != std::string_view::npos) {
                shutdown_called = true;
                agent->Shutdown();
            }
        });
        stats_ptr->enqueueStats(URL_STATS);
        stats_ptr->consumeToken();
        std::weak_ptr<AgentImpl> weak = agent;
        agent.reset();
        const bool released = wait_for_condition([&] { return weak.expired(); },
                                                 std::chrono::seconds(1));
        _exit(shutdown_called && released ? 0 : 1);
    }, ::testing::ExitedWithCode(0), "");
}

TEST(AgentShutdownDeadlineTest, DetachedTeardownRunnerStillReachesTheLog) {
    ShutdownDeadlineGuard deadline_guard(std::chrono::milliseconds(200));

    WedgedRegisterGrpcAgent* wedged = nullptr;
    auto agent = make_wedged_agent(make_test_config(), &wedged);

    const auto log_file =
        (std::filesystem::temp_directory_path() / "pinpoint_detached_teardown.log").string();
    std::error_code ec;
    std::filesystem::remove(log_file, ec);

    // However this test exits, put the logger back on stdout: shutdown()
    // leaves a file logger closed, which would mute every later test.
    struct LoggerGuard {
        ~LoggerGuard() { Logger::getInstance().setFileLogger("", 0); }
    } logger_guard;
    Logger::getInstance().setLogLevel("info");
    Logger::getInstance().setFileLogger(log_file, 10);

    agent->Shutdown();  // returns on the deadline with the reaper detached

    std::weak_ptr<AgentImpl> weak = agent;
    agent.reset();
    wedged->release();
    // The reaper releases its keep-alive as it exits, which is after it has
    // logged its completion line and closed the logger.
    ASSERT_TRUE(wait_for_condition([&] { return weak.expired(); }, std::chrono::seconds(5)))
        << "the reaper must release the agent once the wedged worker finishes";

    std::ifstream ifs(log_file);
    const std::string content{std::istreambuf_iterator<char>(ifs),
                              std::istreambuf_iterator<char>()};
    EXPECT_NE(content.find("background teardown finished"), std::string::npos)
        << "the detached reaper's completion line never reached the log; log was:\n"
        << content;

    std::filesystem::remove(log_file, ec);
}

TEST(AgentShutdownDeadlineTest, DetachedTeardownReleasesHostSinkBeforeReturning) {
    ShutdownDeadlineGuard deadline_guard(std::chrono::milliseconds(30));
    WedgedRegisterGrpcAgent* wedged = nullptr;
    auto agent = make_wedged_agent(make_test_config(), &wedged);
    struct LoggerGuard {
        ~LoggerGuard() {
            Logger::getInstance().setSink({});
            Logger::getInstance().setFileLogger("", 0);
        }
    } logger_guard;
    std::atomic<bool> returned{false};
    std::atomic<int> late_calls{0};
    auto host_state = std::make_shared<int>(0);
    std::weak_ptr<int> weak_host = host_state;
    Logger::getInstance().setLogLevel("info");
    Logger::getInstance().setSink(
        [&, host_state](const char*, const char*) {
            if (returned.load()) ++late_calls;
        });
    host_state.reset();

    agent->Shutdown();
    returned = true;
    EXPECT_TRUE(weak_host.expired()) << "Shutdown must release the host callback";

    std::weak_ptr<AgentImpl> weak_agent = agent;
    agent.reset();
    wedged->release();
    EXPECT_TRUE(wait_for_condition([&] { return weak_agent.expired(); }, std::chrono::seconds(5)));
    EXPECT_EQ(late_calls.load(), 0) << "stragglers must not call the host after Shutdown";
    Logger::getInstance().setSink({});
}

namespace {

// Collects every log line through the host sink for the guard's lifetime,
// then restores the default logger so later tests are unaffected.
class LogCapture {
public:
    LogCapture() {
        Logger::getInstance().setLogLevel("info");
        Logger::getInstance().setSink([this](const char*, const char* message) {
            std::lock_guard<std::mutex> lock(mutex_);
            lines_ += message;
            lines_ += '\n';
        });
    }
    ~LogCapture() {
        Logger::getInstance().setSink({});
        Logger::getInstance().setFileLogger("", 0);
    }

    std::string lines() {
        std::lock_guard<std::mutex> lock(mutex_);
        return lines_;
    }

private:
    std::mutex mutex_;
    std::string lines_;
};

// A GrpcAgent whose boot registration succeeds and whose AgentInfo re-send
// scheduler then wedges in registerAgent() until released — a scheduler
// thread that ignores its stop signal, so stopAgentInfo()'s join is the
// shutdown straggler. It is not a table worker: without the dedicated flag
// the deadline report cannot name it.
class WedgedSchedulerGrpcAgent : public TestableGrpcAgent {
public:
    explicit WedgedSchedulerGrpcAgent(std::shared_ptr<const Config> config)
        : TestableGrpcAgent(std::move(config)) {}

    GrpcRequestStatus registerAgent() override {
        std::unique_lock<std::mutex> lock(m_);
        if (calls_++ == 0) {
            return SEND_OK;  // boot-phase registration on the init thread
        }
        wedged_ = true;
        cv_.notify_all();
        cv_.wait(lock, [this] { return released_; });
        return SEND_FAIL;
    }

    bool waitUntilWedged(std::chrono::milliseconds timeout) {
        std::unique_lock<std::mutex> lock(m_);
        return cv_.wait_for(lock, timeout, [this] { return wedged_; });
    }

    void release() {
        std::lock_guard<std::mutex> lock(m_);
        released_ = true;
        cv_.notify_all();
    }

private:
    std::mutex m_;
    std::condition_variable cv_;
    int calls_{0};
    bool wedged_{false};
    bool released_{false};
};

}  // namespace

// The deadline report must name the worker that is still running: here the
// init thread, wedged in the boot-phase registration.
TEST(AgentShutdownDeadlineTest, DeadlineReportNamesTheStragglingWorker) {
    ShutdownDeadlineGuard deadline_guard(std::chrono::milliseconds(50));
    WedgedRegisterGrpcAgent* wedged = nullptr;
    auto agent = make_wedged_agent(make_test_config(), &wedged);
    LogCapture log;

    agent->Shutdown();
    const auto lines = log.lines();
    EXPECT_NE(lines.find("exceeded the 50ms deadline"), std::string::npos) << lines;
    EXPECT_NE(lines.find("still running: init"), std::string::npos)
        << "the wedged init worker must be named; log was:\n" << lines;
    EXPECT_EQ(lines.find("none (checked"), std::string::npos) << lines;

    std::weak_ptr<AgentImpl> weak = agent;
    agent.reset();
    wedged->release();
    EXPECT_TRUE(wait_for_condition([&] { return weak.expired(); }, std::chrono::seconds(5)));
}

// The AgentInfo scheduler is owned by GrpcAgent, outside the worker table;
// when its join is what overruns the deadline the report must still say so
// instead of listing nothing.
TEST(AgentShutdownDeadlineTest, DeadlineReportNamesTheAgentInfoScheduler) {
    ShutdownDeadlineGuard deadline_guard(std::chrono::milliseconds(100));
    auto cfg = make_test_config();
    cfg->collector.agent_info.refresh_interval_ms = 10;  // first re-send right after boot

    auto wedged_owner = std::make_unique<WedgedSchedulerGrpcAgent>(cfg);
    auto* wedged = wedged_owner.get();
    wedged->injectMockStubs();
    auto grpc_metadata = std::make_unique<TestableGrpcMetadata>(cfg);
    auto grpc_span = std::make_unique<TestableGrpcSpan>(cfg);
    auto grpc_stat = std::make_unique<TestableGrpcStats>(cfg);
    grpc_metadata->injectMockStubs();
    grpc_span->injectMockStubs();
    grpc_stat->injectMockStubs();
    auto agent = AgentImpl::createShared(
        cfg, std::move(wedged_owner), std::move(grpc_metadata),
        std::move(grpc_span), std::move(grpc_stat));
    agent->Start();
    ASSERT_TRUE(wedged->waitUntilWedged(std::chrono::seconds(5)))
        << "the scheduler never reached its first re-send";
    LogCapture log;

    agent->Shutdown();
    const auto lines = log.lines();
    EXPECT_NE(lines.find("exceeded the 100ms deadline"), std::string::npos) << lines;
    EXPECT_NE(lines.find("agent-info scheduler"), std::string::npos)
        << "the wedged AgentInfo scheduler must be named; log was:\n" << lines;

    std::weak_ptr<AgentImpl> weak = agent;
    agent.reset();
    wedged->release();
    EXPECT_TRUE(wait_for_condition([&] { return weak.expired(); }, std::chrono::seconds(5)));
}

// Dropping the last reference WITHOUT Shutdown() must be just as bounded:
// the SharedDeleter runs the teardown under the deadline and, on expiry,
// defers destruction to the teardown runner instead of joining unbounded.
// The object stays leaked exactly as long as the straggler runs and is
// destroyed once it finishes.
TEST(AgentShutdownDeadlineTest, ReleaseWithoutShutdownDefersDestructionWhenWedged) {
    ShutdownDeadlineGuard deadline_guard(std::chrono::milliseconds(200));

    WedgedRegisterGrpcAgent* wedged = nullptr;
    auto agent = make_wedged_agent(make_test_config(), &wedged);
    const auto destroyed = wedged->destroyedFlag();

    const auto start = std::chrono::steady_clock::now();
    agent.reset();  // final release, deliberately without Shutdown()
    const auto elapsed = std::chrono::steady_clock::now() - start;
    EXPECT_LT(elapsed, std::chrono::seconds(2))
        << "the final release must return by the deadline even with a wedged worker";

    // Destruction was deferred, not skipped-and-freed: the object (and the
    // wedged client it owns) must still be alive while the worker runs.
    EXPECT_FALSE(destroyed->load())
        << "the runner must not destroy the agent while a worker still runs";

    // Once the straggler finishes, the runner joins it and destroys the agent.
    wedged->release();
    EXPECT_TRUE(wait_for_condition([&] { return destroyed->load(); }, std::chrono::seconds(5)))
        << "the runner must destroy the agent once the wedged worker finishes";
}

// --- URL filter tests ---

TEST_F(AgentImplTest, UrlFilterExcludesMatchingUrl) {
    auto cfg = make_test_config();
    cfg->http.server.exclude_url = {"/health", "/status"};
    auto agent = make_test_agent(cfg);
    wait_agent_enabled(agent);

    auto span = agent->NewSpan("op", "/health");
    // /health is filtered — should return noop span
    // Noop span's End() should not crash
    span->EndSpan();

    agent->Shutdown();
}

TEST_F(AgentImplTest, MethodFilterExcludesMatchingMethod) {
    auto cfg = make_test_config();
    cfg->http.server.exclude_method = {"OPTIONS"};
    auto agent = make_test_agent(cfg);
    wait_agent_enabled(agent);

    NoopTraceContextReader reader;
    auto span = agent->NewSpan("op", "/api", "OPTIONS", reader);
    EXPECT_FALSE(span->IsSampled()) << "an excluded method should yield a noop span";
    span->EndSpan();

    agent->Shutdown();
}

TEST_F(AgentImplTest, MethodFilterAppliesToHeaderMapOverload) {
    // Binding layers create spans from a pre-extracted header map; without a
    // method on that path the filter is skipped (NewSpan treats an empty
    // method as "not HTTP"), which is the reason the overload exists.
    auto cfg = make_test_config();
    cfg->http.server.exclude_method = {"options"};
    auto agent = make_test_agent(cfg);
    wait_agent_enabled(agent);

    const std::map<std::string, std::string> no_headers;

    auto excluded = agent->NewSpan("op", "/api", "OPTIONS", no_headers);
    EXPECT_FALSE(excluded->IsSampled()) << "matching is case-insensitive";
    EXPECT_EQ(excluded->GetSpanId(), 0) << "a filtered span is the noop span";
    excluded->EndSpan();

    auto admitted = agent->NewSpan("op", "/api", "GET", no_headers);
    EXPECT_TRUE(admitted->IsSampled());
    admitted->EndSpan();

    // An empty method means "not HTTP" (messaging consumers, gRPC): never
    // filtered, matching the reader overload.
    auto unfiltered = agent->NewSpan("op", "/api", "", no_headers);
    EXPECT_TRUE(unfiltered->IsSampled());
    unfiltered->EndSpan();

    agent->Shutdown();
}

// --- Status error tests ---

TEST_F(AgentImplTest, IsStatusFailWithDefault5xx) {
    // Default config has status_errors = {"5xx"}
    EXPECT_FALSE(agent_->isStatusFail(200));
    EXPECT_FALSE(agent_->isStatusFail(404));
    EXPECT_TRUE(agent_->isStatusFail(500));
    EXPECT_TRUE(agent_->isStatusFail(503));
}

TEST_F(AgentImplTest, IsStatusFailWithConfiguredErrors) {
    auto cfg = make_test_config();
    cfg->http.server.status_errors = {"500", "503"};
    auto agent = make_test_agent(cfg);
    wait_agent_enabled(agent);

    EXPECT_TRUE(agent->isStatusFail(500));
    EXPECT_TRUE(agent->isStatusFail(503));
    EXPECT_FALSE(agent->isStatusFail(502));
    EXPECT_FALSE(agent->isStatusFail(404));

    agent->Shutdown();
}

// --- ReloadConfig tests ---

TEST_F(AgentImplTest, ReloadConfigUpdatesSampling) {
    auto new_cfg = make_test_config();
    new_cfg->sampling.counter_rate = 100;
    agent_->reloadConfig(new_cfg);

    auto config = agent_->getConfig();
    EXPECT_EQ(config->sampling.counter_rate, 100);
}

TEST(AgentReloadTest, UnchangedSamplingConfigKeepsSamplerCounterAcrossReloads) {
    auto cfg = make_test_config();
    cfg->sampling.counter_rate = 100;
    auto agent = make_test_agent(cfg);
    ASSERT_TRUE(wait_for_condition([&] { return agent->Enable(); }, std::chrono::seconds(3)));

    EXPECT_TRUE(agent->NewSpan("op", "/first")->IsSampled())
        << "the first request is always sampled (pre-increment counter)";
    EXPECT_FALSE(agent->NewSpan("op", "/second")->IsSampled());

    // Two reloads that leave Sampling.* alone but do change something else.
    for (int i = 0; i < 2; ++i) {
        auto same_sampling = make_test_config();
        same_sampling->sampling.counter_rate = 100;
        same_sampling->http.server.exclude_url = {"/excluded"};
        agent->reloadConfig(same_sampling);

        EXPECT_FALSE(agent->NewSpan("op", "/after-reload")->IsSampled())
            << "reload " << i << " must not restart the sampling counter";
    }

    // A real Sampling.* change does rebuild, and the fresh counter samples the
    // next request.
    auto changed = make_test_config();
    changed->sampling.counter_rate = 50;
    agent->reloadConfig(changed);
    EXPECT_TRUE(agent->NewSpan("op", "/after-change")->IsSampled())
        << "a changed CounterRate must rebuild the sampler";

    agent->Shutdown();
}

TEST(AgentReloadTest, PercentRateZeroReloadStopsAndResumesSampling) {
    auto percent_cfg = [](const double rate) {
        auto cfg = make_test_config();
        cfg->sampling.type = std::string(PERCENT_SAMPLING);
        cfg->sampling.percent_rate = rate;
        return cfg;
    };

    auto agent = make_test_agent(percent_cfg(50.0));
    ASSERT_TRUE(wait_for_condition([&] { return agent->Enable(); }, std::chrono::seconds(3)));

    // 50% admits on a remainder in (0, rate], so requests 1, 3, 5, ...
    EXPECT_TRUE(agent->NewSpan("op", "/1")->IsSampled());
    EXPECT_FALSE(agent->NewSpan("op", "/2")->IsSampled());

    agent->reloadConfig(percent_cfg(0.0));
    for (int i = 0; i < 100; ++i) {
        ASSERT_FALSE(agent->NewSpan("op", "/off")->IsSampled())
            << "request " << i << ": PercentRate 0 must sample nothing";
    }

    // Back to 50%: the rate change rebuilds the sampler, so the counter starts
    // over and the next request is sampled again.
    agent->reloadConfig(percent_cfg(50.0));
    EXPECT_TRUE(agent->NewSpan("op", "/back-1")->IsSampled());
    EXPECT_FALSE(agent->NewSpan("op", "/back-2")->IsSampled());
    EXPECT_TRUE(agent->NewSpan("op", "/back-3")->IsSampled());

    agent->Shutdown();
}

TEST(AgentReloadTest, UnchangedCallstackThroughputKeepsExceptionLimiterAcrossReloads) {
    auto cfg = make_test_config();
    cfg->enable_callstack_trace = true;
    cfg->callstack_trace_new_throughput = 1;  // one new chain per second
    auto agent = make_test_agent(cfg);
    ASSERT_TRUE(wait_for_condition([&] { return agent->Enable(); }, std::chrono::seconds(3)));

    MockCallStackReader reader;
    reader.AddFrame("/lib/app.so", "boom", "/src/boom.cpp", 1);

    const auto record_error = [&reader](const SpanPtr& span) {
        auto* event = span->NewSpanEvent("op");
        event->SetError("Boom", "boom", reader);
        return std::dynamic_pointer_cast<SpanImpl>(span)->getExceptions().size();
    };

    auto first = agent->NewSpan("op", "/err-1");
    ASSERT_TRUE(first->IsSampled());
    ASSERT_EQ(record_error(first), 1u) << "the fresh bucket's one token admits this chain";

    // The bucket refills at 1/s, so the assertions below assume the reload and
    // the second chain land inside that second — they follow immediately.
    auto same_throughput = make_test_config();
    same_throughput->enable_callstack_trace = true;
    same_throughput->callstack_trace_new_throughput = 1;
    same_throughput->http.server.exclude_url = {"/excluded"};
    agent->reloadConfig(same_throughput);

    auto second = agent->NewSpan("op", "/err-2");
    ASSERT_TRUE(second->IsSampled());
    EXPECT_EQ(record_error(second), 0u)
        << "a reload must not refill the exception-chain bucket";

    // Changing the throughput does rebuild it, full.
    auto changed = make_test_config();
    changed->enable_callstack_trace = true;
    changed->callstack_trace_new_throughput = 2;
    agent->reloadConfig(changed);

    auto third = agent->NewSpan("op", "/err-3");
    ASSERT_TRUE(third->IsSampled());
    EXPECT_EQ(record_error(third), 1u)
        << "a changed CallstackTraceNewThroughput must rebuild the limiter";

    agent->Shutdown();
}

TEST_F(AgentImplTest, ReloadConfigUpdatesUrlFilter) {
    auto new_cfg = make_test_config();
    new_cfg->http.server.exclude_url = {"/excluded"};
    agent_->reloadConfig(new_cfg);

    auto span = agent_->NewSpan("op", "/excluded");
    // Should be filtered — noop span
    span->EndSpan();
}

// --- Disabled agent test (no background thread startup) ---

class AgentImplDisabledTest : public ::testing::Test {};

TEST_F(AgentImplDisabledTest, DisabledConfigReturnsNotEnabled) {
    auto cfg = make_test_config();
    cfg->sampling.counter_rate = 0;
    auto agent = make_test_agent(cfg);

    // Even with sampling rate 0, the agent itself is enabled after AgentInfo succeeds.
    wait_for_condition([&] { return agent->Enable(); }, std::chrono::seconds(3));

    // NewSpan should return unsampled span (not noop)
    auto span = agent->NewSpan("op", "/test");
    ASSERT_NE(span, nullptr);

    agent->Shutdown();
}

// --- StartAgent tests ---

class StartAgentTest : public ::testing::Test {
protected:
    // Configuration sources flow through AgentOptions now; these fixture
    // shims keep the two-step test shape (set_config_string(...) then
    // StartAgent()/make_config()) while routing through the real API.
    AgentOptions options_;
    void set_config_string(std::string_view yaml) { options_.config_yaml = yaml; }
    void set_config_file_path(std::string_view path) { options_.config_file_path = path; }
    std::shared_ptr<Config> make_config(const std::shared_ptr<const Config>& old = nullptr) {
        return pinpoint::make_config(options_, old);
    }
    bool StartAgent() { return pinpoint::StartAgent(options_); }

    void SetUp() override {
        // Ensure clean global state
        reset_global_agent();
        options_ = AgentOptions{};
        const auto* test_info = ::testing::UnitTest::GetInstance()->current_test_info();
        log_file_ = std::filesystem::temp_directory_path() /
                    (std::string("test_pinpoint_") + test_info->test_suite_name() +
                     "_" + test_info->name() + ".log");
        watcher_config_file_ = std::filesystem::temp_directory_path() /
                    (std::string("test_pinpoint_") + test_info->test_suite_name() +
                     "_" + test_info->name() + ".yaml");
        cleanup_log_file();
        cleanup_watcher_config_file();
    }

    void TearDown() override {
        // Drop the sink before anything below can log: a test's sink lambda
        // captures its own stack frame, which is already gone by TearDown.
        Logger::getInstance().setSink({});

        // Shutdown any global agent and clean up
        auto agent = GlobalAgent();
        auto agent_impl = std::dynamic_pointer_cast<AgentImpl>(agent);
        if (agent_impl) {
            agent_impl->Shutdown();
        }
        reset_global_agent();
        options_ = AgentOptions{};
        Logger::getInstance().shutdown();
        Logger::getInstance().setLogLevel("info");
        cleanup_log_file();
        cleanup_watcher_config_file();
    }

    // Install a mock-based agent as the global agent with the given config.
    // Pass options to give the agent a config-file watcher.
    std::shared_ptr<AgentImpl> install_mock_agent(std::shared_ptr<Config> cfg,
                                                  const AgentOptions& options = {}) {
        auto agent = make_test_agent(cfg, AgentImpl::kDefaultCacheSize, options);
        set_global_agent(agent);
        wait_agent_enabled(agent);
        return agent;
    }

    // Create a config that matches make_config() YAML defaults for non-reloadable fields
    // so that stopXxxWorker() methods work correctly after reloadConfig
    static std::shared_ptr<Config> make_test_config_for_create_agent() {
        auto cfg = make_test_config();
        cfg->http.url_stat.enable = false;
        return cfg;
    }

    static void wait_agent_enabled(const std::shared_ptr<AgentImpl>& agent, int timeout_ms = 3000) {
        wait_for_condition([&] { return agent->Enable(); }, std::chrono::milliseconds(timeout_ms));
    }

    void start_log_capture() {
        Logger::getInstance().shutdown();
        cleanup_log_file();
        Logger::getInstance().setLogLevel("info");
        Logger::getInstance().setFileLogger(log_file_.string(), 10);
    }

    std::string read_captured_log() {
        Logger::getInstance().shutdown();
        std::ifstream ifs(log_file_);
        return {std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>()};
    }

    void cleanup_log_file() {
        std::error_code ec;
        std::filesystem::remove(log_file_, ec);
        std::filesystem::remove(log_file_.string() + ".1", ec);
    }

    // enable_watcher=true opts in to the config-file watcher
    // (EnableConfigFileWatcher); false omits the key entirely, exercising
    // the default-off behavior.
    void write_watcher_config(int counter_rate, std::string_view application_name,
                              bool exclude_test_url, bool enable_watcher = true) const {
        std::ofstream config_file(watcher_config_file_);
        ASSERT_TRUE(config_file.is_open());
        config_file
            << "ApplicationName: " << application_name << "\n"
            << "AgentName: test-agent-name\n"
            << "UidVersion: v3\n"
            << "Enable: true\n";
        if (enable_watcher) {
            config_file << "EnableConfigFileWatcher: true\n";
        }
        config_file
            << "Collector:\n"
            << "  GrpcHost: 127.0.0.1\n"
            << "  GrpcAgentPort: 9991\n"
            << "  GrpcSpanPort: 9993\n"
            << "  GrpcStatPort: 9992\n"
            << "Sampling:\n"
            << "  Type: COUNTER\n"
            << "  CounterRate: " << counter_rate << "\n"
            << "Http:\n"
            << "  Server:\n"
            << "    ExcludeUrl: "
            << (exclude_test_url ? "[/watcher-excluded]" : "[]") << "\n";
        ASSERT_TRUE(config_file.good());
    }

    void cleanup_watcher_config_file() {
        std::error_code ec;
        std::filesystem::remove(watcher_config_file_, ec);
    }

    std::filesystem::path log_file_;
    std::filesystem::path watcher_config_file_;

    static constexpr const char* kBaseConfigYaml = R"(
ApplicationName: test-app
AgentName: test-agent-name
UidVersion: v3
Enable: true
Collector:
  GrpcHost: 127.0.0.1
  GrpcAgentPort: 9991
  GrpcSpanPort: 9993
  GrpcStatPort: 9992
Sampling:
  Type: COUNTER
  CounterRate: 1
)";
};

// StartAgent() is one-shot per process: a second call reports success but
// leaves the running agent untouched. Config changes flow through the
// config-file watcher (or an explicit reloadConfig()), not through repeated
// StartAgent() calls.
TEST_F(StartAgentTest, StartAgentAgainReturnsRunningAgentUnchanged) {
    // 1. Install a mock agent as the global agent
    auto cfg = make_test_config_for_create_agent();
    auto original_agent = install_mock_agent(cfg);
    ASSERT_TRUE(original_agent->Enable());
    EXPECT_EQ(original_agent->getConfig()->sampling.counter_rate, 1);

    // 2. Call StartAgent() again with a different config source
    std::string changed_config = R"(
ApplicationName: test-app
AgentName: test-agent-name
Enable: true
Collector:
  GrpcHost: 127.0.0.1
  GrpcAgentPort: 9991
  GrpcSpanPort: 9993
  GrpcStatPort: 9992
Sampling:
  Type: COUNTER
  CounterRate: 50
)";
    set_config_string(changed_config);
    EXPECT_TRUE(StartAgent()) << "a repeated StartAgent() must report success";

    // 3. Verify: the running instance stays installed, untouched
    auto installed = std::dynamic_pointer_cast<AgentImpl>(GlobalAgent());
    ASSERT_NE(installed, nullptr) << "the global agent must stay a real agent, not noop";
    EXPECT_EQ(installed.get(), original_agent.get()) << "the running agent must stay installed";
    EXPECT_EQ(installed->getConfig()->sampling.counter_rate, 1)
        << "a repeated StartAgent() must not reload the running config";
}

// The sink follows the same one-shot rule: a repeated StartAgent() whose
// options carry no sink must not re-route the running agent's log back to the
// file/stdout — its logs still belong to the host pipeline the first call set.
TEST_F(StartAgentTest, StartAgentAgainKeepsTheRunningAgentsLogSink) {
    auto cfg = make_test_config_for_create_agent();
    auto original_agent = install_mock_agent(cfg);
    ASSERT_TRUE(original_agent->Enable());

    std::atomic<int> sink_calls{0};
    Logger::getInstance().setSink([&](const char*, const char*) { sink_calls.fetch_add(1); });

    set_config_string(kBaseConfigYaml);
    ASSERT_TRUE(options_.log_sink == nullptr) << "this call deliberately carries no sink";
    EXPECT_TRUE(StartAgent());

    const int before = sink_calls.load();
    Logger::getInstance().logWarn("test.cpp", 1, "still routed to the host");
    EXPECT_EQ(sink_calls.load(), before + 1)
        << "a repeated StartAgent() must leave the running agent's sink installed";
}

TEST_F(StartAgentTest, LogSinkCanShutdownDuringRepeatedStart) {
    auto agent = install_mock_agent(make_test_config_for_create_agent());
    ASSERT_TRUE(agent->Enable());

    std::atomic<bool> shutdown_called{false};
    Logger::getInstance().setSink([&](const char*, const char* message) {
        if (std::string_view(message).find("called again") != std::string_view::npos) {
            shutdown_called = true;
            GlobalAgent()->Shutdown();
        }
    });

    set_config_string(kBaseConfigYaml);
    EXPECT_TRUE(StartAgent());
    EXPECT_TRUE(shutdown_called);
    EXPECT_EQ(std::dynamic_pointer_cast<AgentImpl>(GlobalAgent()), nullptr);
}

// A failed StartAgent() must drop the host sink it installed before parsing
// the config: no agent is published, so pt_agent_shutdown() reaches the noop
// agent and a pure-C host has no other way to detach it. Leaving it would call
// into userdata the host frees after the failure on the next warning.
TEST_F(StartAgentTest, StartAgentFailureDropsTheHostLogSink) {
    std::atomic<int> sink_calls{0};
    options_.log_sink = [&](const char*, const char*) { sink_calls.fetch_add(1); };
    // check() fails on the empty application name.
    set_config_string(R"(
ApplicationName: ""
Collector:
  GrpcHost: 127.0.0.1
)");
    ASSERT_FALSE(StartAgent());
    EXPECT_GT(sink_calls.load(), 0) << "the refusal itself is reported through the sink";

    const int before = sink_calls.load();
    Logger::getInstance().logWarn("test.cpp", 1, "must not reach the host");
    EXPECT_EQ(sink_calls.load(), before)
        << "a failed StartAgent() must leave no host sink installed";
}

// reloadConfig() with a make_config(options, old) rebuild applies reloadable
// fields — the same path the config-file watcher drives.
TEST_F(StartAgentTest, ReloadConfigAppliesReloadableFields) {
    auto cfg = make_test_config_for_create_agent();
    auto agent = install_mock_agent(cfg);
    ASSERT_TRUE(agent->Enable());
    EXPECT_EQ(agent->getConfig()->sampling.counter_rate, 1);

    std::string reloadable_config = R"(
ApplicationName: test-app
AgentName: test-agent-name
Enable: true
Collector:
  GrpcHost: 127.0.0.1
  GrpcAgentPort: 9991
  GrpcSpanPort: 9993
  GrpcStatPort: 9992
Sampling:
  Type: COUNTER
  CounterRate: 50
)";
    set_config_string(reloadable_config);
    auto reload_cfg = make_config(agent->getConfig());
    ASSERT_NE(reload_cfg, nullptr);
    agent->reloadConfig(reload_cfg);

    EXPECT_EQ(agent->getConfig()->sampling.counter_rate, 50);
}

TEST_F(StartAgentTest, ConfigFileWatcherReloadsChangesAndStopsPromptly) {
    write_watcher_config(1, "test-app", false);
    set_config_file_path(watcher_config_file_.string());

    // Shrink the watcher's poll tick (production default: 1s) so the reload
    // below is picked up in tens of milliseconds. Also verifies the injected
    // interval is honored: with the 1s default the shortened waits in this
    // test would never observe a reload. Reset in ScopedPollInterval so later
    // watcher starts see the production default again.
    struct ScopedPollInterval {
        ~ScopedPollInterval() { set_config_watcher_poll_interval(std::chrono::milliseconds(0)); }
    } reset_poll_interval;
    set_config_watcher_poll_interval(std::chrono::milliseconds(20));

    auto initial_config = make_config();
    ASSERT_NE(initial_config, nullptr);
    // The options carry the config file path, so the agent's Start() installs
    // its own watcher on that file.
    auto agent = install_mock_agent(initial_config, options_);
    ASSERT_TRUE(agent->Enable());
    ASSERT_EQ(agent->getConfig()->sampling.counter_rate, 1);

    // Let the watcher seed its initial mtime and complete one polling tick.
    // The later explicit mtime change keeps this deterministic even on file
    // systems with coarse timestamp resolution.
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    std::error_code ec;
    const auto previous_mtime =
        std::filesystem::last_write_time(watcher_config_file_, ec);
    ASSERT_FALSE(ec);

    write_watcher_config(50, "attempted-app-name-change", true);
    std::filesystem::last_write_time(
        watcher_config_file_, previous_mtime + std::chrono::seconds(5), ec);
    ASSERT_FALSE(ec);

    wait_for_condition([&] { return agent->getConfig()->sampling.counter_rate == 50; },
                       std::chrono::seconds(4));

    const auto reloaded = agent->getConfig();
    ASSERT_EQ(reloaded->sampling.counter_rate, 50);
    EXPECT_EQ(reloaded->app_name_, "test-app")
        << "non-reloadable identity must be retained";
    auto excluded = agent->NewSpan("watcher.test", "/watcher-excluded");
    ASSERT_NE(excluded, nullptr);
    EXPECT_FALSE(excluded->IsSampled());
    excluded->EndSpan();

    const auto stop_started = std::chrono::steady_clock::now();
    agent->Shutdown();
    const auto stop_elapsed = std::chrono::steady_clock::now() - stop_started;
    EXPECT_LT(stop_elapsed, std::chrono::milliseconds(2000));

    EXPECT_FALSE(agent->Enable());
}

// EnableConfigFileWatcher defaults to false: without opting in, an agent
// started with a config file path must NOT install the watcher, so editing
// the file at runtime leaves the running config untouched.
TEST_F(StartAgentTest, ConfigFileWatcherNotInstalledByDefault) {
    write_watcher_config(1, "test-app", false, /*enable_watcher=*/false);
    set_config_file_path(watcher_config_file_.string());

    // A short tick makes the negative check meaningful: with the watcher
    // (wrongly) installed, many polls fit into the wait below and the reload
    // would be observed.
    struct ScopedPollInterval {
        ~ScopedPollInterval() { set_config_watcher_poll_interval(std::chrono::milliseconds(0)); }
    } reset_poll_interval;
    set_config_watcher_poll_interval(std::chrono::milliseconds(20));

    auto initial_config = make_config();
    ASSERT_NE(initial_config, nullptr);
    EXPECT_FALSE(initial_config->enable_config_file_watcher);
    auto agent = install_mock_agent(initial_config, options_);
    ASSERT_TRUE(agent->Enable());
    ASSERT_EQ(agent->getConfig()->sampling.counter_rate, 1);

    std::error_code ec;
    const auto previous_mtime =
        std::filesystem::last_write_time(watcher_config_file_, ec);
    ASSERT_FALSE(ec);
    write_watcher_config(50, "test-app", false, /*enable_watcher=*/false);
    std::filesystem::last_write_time(
        watcher_config_file_, previous_mtime + std::chrono::seconds(5), ec);
    ASSERT_FALSE(ec);

    // Give a hypothetical watcher ample polls to pick the change up, then
    // verify nothing was reloaded.
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    EXPECT_EQ(agent->getConfig()->sampling.counter_rate, 1)
        << "config must not be hot-reloaded when EnableConfigFileWatcher is off";

    agent->Shutdown();
    EXPECT_FALSE(agent->Enable());
}

TEST_F(StartAgentTest, ConfigFileWatcherStopWakesLongPollTick) {
    write_watcher_config(1, "test-app", false);

    // A 5s tick makes an un-woken wait unmissable: if the stop signal did not
    // interrupt the wait, join would block for seconds and the assertion
    // below would fail loudly.
    struct ScopedPollInterval {
        ~ScopedPollInterval() { set_config_watcher_poll_interval(std::chrono::milliseconds(0)); }
    } reset_poll_interval;
    set_config_watcher_poll_interval(std::chrono::milliseconds(5000));

    ConfigFileWatcher watcher(watcher_config_file_.string(), [] {});
    watcher.start();
    // Give the watcher thread time to enter its tick wait.
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    const auto stop_started = std::chrono::steady_clock::now();
    watcher.stop();
    const auto stop_elapsed = std::chrono::steady_clock::now() - stop_started;
    EXPECT_LT(stop_elapsed, std::chrono::milliseconds(900))
        << "stop must wake the poll-tick wait instead of sitting it out";
}

TEST_F(StartAgentTest, ConfigFileWatcherReportsAMissingFileOnceAndRecovers) {
    write_watcher_config(1, "test-app", false);

    struct ScopedPollInterval {
        ~ScopedPollInterval() { set_config_watcher_poll_interval(std::chrono::milliseconds(0)); }
    } reset_poll_interval;
    set_config_watcher_poll_interval(std::chrono::milliseconds(10));

    std::atomic<int> reloads{0};
    start_log_capture();
    ConfigFileWatcher watcher(watcher_config_file_.string(), [&] { ++reloads; });
    watcher.start();
    // Several ticks over the untouched file: nothing to report either way.
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    ASSERT_EQ(reloads.load(), 0);

    cleanup_watcher_config_file();
    // ~30 ticks with the file absent. Pre-fix this was ~30 WARN lines.
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    EXPECT_EQ(reloads.load(), 0) << "a missing file must not trigger a reload";

    write_watcher_config(50, "test-app", false);
    EXPECT_TRUE(wait_for_condition([&] { return reloads.load() >= 1; },
                                   std::chrono::seconds(3)))
        << "a re-created config file must be reloaded";

    // Stop before reading: read_captured_log() shuts the logger down.
    watcher.stop();
    const auto log = read_captured_log();

    // Count every warning about the config file, not just the current
    // wording: pre-fix the loop emitted one "failed to watch config file"
    // per tick, which is exactly what must not come back.
    size_t warnings = 0;
    std::istringstream lines(log);
    for (std::string line; std::getline(lines, line);) {
        if (line.find("[warning]") != std::string::npos &&
            line.find("config file") != std::string::npos) {
            ++warnings;
        }
    }
    EXPECT_EQ(warnings, 1u)
        << "the missing file must be reported once, not once per tick; log:\n" << log;
    EXPECT_NE(log.find("config file is missing"), std::string::npos)
        << "the gap must be reported at least once; log:\n" << log;
    EXPECT_NE(log.find("config file is back"), std::string::npos)
        << "the recovery must be reported once; log:\n" << log;
}

// make_config(options, old) + reloadConfig() retains non-reloadable fields
// (identity, collector) with a warning, while reloadable fields still apply.
TEST_F(StartAgentTest, ReloadConfigRetainsNonReloadableFields) {
    auto cfg = make_test_config_for_create_agent();
    auto agent = install_mock_agent(cfg);
    ASSERT_TRUE(agent->Enable());

    // Changes non-reloadable fields (app name, collector port) AND a
    // reloadable one (counter rate) at once.
    std::string non_reloadable_config = R"(
ApplicationName: different-app-name
AgentName: test-agent-name
Enable: true
Collector:
  GrpcHost: 127.0.0.1
  GrpcAgentPort: 8888
  GrpcSpanPort: 9993
  GrpcStatPort: 9992
Sampling:
  Type: COUNTER
  CounterRate: 7
)";
    set_config_string(non_reloadable_config);

    start_log_capture();
    auto reload_cfg = make_config(agent->getConfig());
    const auto log = read_captured_log();
    ASSERT_NE(reload_cfg, nullptr);
    agent->reloadConfig(reload_cfg);

    // A non-reloadable change does not block the reload: the running values
    // are retained (with a warning) and the reloadable fields are applied.
    EXPECT_NE(log.find("[warning]"), std::string::npos);
    EXPECT_NE(log.find("non-reloadable config fields changed at runtime"), std::string::npos);
    EXPECT_EQ(agent->getAppName(), "test-app");
    EXPECT_EQ(agent->getConfig()->app_name_, "test-app");
    EXPECT_EQ(agent->getConfig()->collector.agent_port, 9991);
    // The reloadable counter rate still takes effect.
    EXPECT_EQ(agent->getConfig()->sampling.counter_rate, 7);
}

TEST_F(StartAgentTest, ReloadConfigAppliesUrlFilter) {
    // 1. Install a mock agent as the global agent
    auto cfg = make_test_config_for_create_agent();
    auto agent = install_mock_agent(cfg);
    ASSERT_TRUE(agent->Enable());

    // Verify no URL filter initially — /health should produce a real span
    auto span_before = agent->NewSpan("op", "/health");
    ASSERT_NE(span_before, nullptr);

    // 2. Reload with exclude_url added
    std::string config_with_filter = R"(
ApplicationName: test-app
AgentName: test-agent-name
Enable: true
Collector:
  GrpcHost: 127.0.0.1
  GrpcAgentPort: 9991
  GrpcSpanPort: 9993
  GrpcStatPort: 9992
Sampling:
  Type: COUNTER
  CounterRate: 1
Http:
  Server:
    ExcludeUrl:
      - /health
)";
    set_config_string(config_with_filter);
    auto reload_cfg = make_config(agent->getConfig());
    ASSERT_NE(reload_cfg, nullptr);
    agent->reloadConfig(reload_cfg);

    // 3. Verify: /health is now filtered
    auto span_after = agent->NewSpan("op", "/health");
    // Filtered URL returns noop span — EndSpan should not crash
    span_after->EndSpan();
}

TEST_F(StartAgentTest, StartAgentFailsWhenConfigInvalid) {
    // No agent exists yet (SetUp resets the global agent). An invalid config
    // (empty app_name fails check()) must fail the start.
    std::string invalid_config = R"(
ApplicationName: ""
Collector:
  GrpcHost: 127.0.0.1
)";
    set_config_string(invalid_config);

    EXPECT_FALSE(StartAgent()) << "StartAgent() must fail when config is invalid";
    // Nothing was installed: GlobalAgent() keeps serving the noop agent.
    EXPECT_EQ(std::dynamic_pointer_cast<AgentImpl>(GlobalAgent()), nullptr)
        << "no agent must be installed when config is invalid";
}

// --- helper::ScopedAgent, the header-only guard around StartAgent() ---

TEST_F(StartAgentTest, ScopedAgentShutsDownTheAgentItStartedAtScopeExit) {
    set_config_string(kBaseConfigYaml);
    std::shared_ptr<AgentImpl> started;
    {
        helper::ScopedAgent guard(options_);
        ASSERT_TRUE(guard.started());
        started = std::dynamic_pointer_cast<AgentImpl>(guard.agent());
        ASSERT_NE(started, nullptr) << "a started guard holds the real agent";
        EXPECT_EQ(GlobalAgent(), guard.agent());
        EXPECT_FALSE(started->isExiting());
    }
    EXPECT_TRUE(started->isExiting()) << "the guard must shut its agent down at scope exit";
    EXPECT_EQ(std::dynamic_pointer_cast<AgentImpl>(GlobalAgent()), nullptr)
        << "and that Shutdown() evicts it from the singleton";
}

TEST_F(StartAgentTest, ScopedAgentEarlyShutdownIsIdempotentAndSparesALaterAgent) {
    set_config_string(kBaseConfigYaml);
    std::shared_ptr<AgentImpl> successor;
    {
        helper::ScopedAgent guard(options_);
        ASSERT_TRUE(guard.started());
        const auto first = std::dynamic_pointer_cast<AgentImpl>(guard.agent());
        ASSERT_NE(first, nullptr);

        guard.Shutdown();
        guard.Shutdown();
        EXPECT_TRUE(first->isExiting());
        EXPECT_FALSE(guard->Enable()) << "the same handle serves the disabled agent now";

        // A restart owned elsewhere, while the guard is still in scope.
        ASSERT_TRUE(StartAgent());
        successor = std::dynamic_pointer_cast<AgentImpl>(GlobalAgent());
        ASSERT_NE(successor, nullptr);
        ASSERT_NE(successor, first);
    }
    EXPECT_FALSE(successor->isExiting())
        << "the guard shuts down only the agent it started, not the global one";
    EXPECT_EQ(std::dynamic_pointer_cast<AgentImpl>(GlobalAgent()), successor);
}

TEST_F(StartAgentTest, ScopedAgentWhoseStartFailedHoldsTheNoopAgent) {
    set_config_string(R"(
ApplicationName: test-app
Enable: false
Collector:
  GrpcHost: 127.0.0.1
)");
    helper::ScopedAgent guard(options_);
    EXPECT_FALSE(guard.started()) << "a disabled config starts nothing";
    EXPECT_EQ(guard.agent(), noopAgent());
    EXPECT_FALSE(guard->Enable());
    // Harmless on the noop agent, as is the destructor's own call.
    guard.Shutdown();
}

// --- Shut-down global agent is replaced, never returned ---
//
// Returning a shut-down agent would hand the caller a permanently disabled
// handle: Start() refuses it for good, so it can never come back online.
// Shutdown() clears the singleton under global_agent_mutex before it sets the
// exiting flag, so the normal path never leaves an exiting agent installed —
// but Shutdown() swallows a failure to take that mutex and tears the agent
// down anyway, which does. Installing an already-shut-down agent reproduces
// exactly that state; StartAgent() must evict it and build a fresh agent.

TEST_F(StartAgentTest, StartAgentReplacesShutdownGlobalAgent) {
    auto cfg = make_test_config_for_create_agent();
    auto dead_agent = install_mock_agent(cfg);
    ASSERT_TRUE(dead_agent->Enable());

    // Shutdown() removes it from the singleton; put it back so the singleton
    // holds an agent that is already exiting.
    dead_agent->Shutdown();
    ASSERT_TRUE(dead_agent->isExiting());
    set_global_agent(dead_agent);
    ASSERT_EQ(std::dynamic_pointer_cast<AgentImpl>(GlobalAgent()).get(), dead_agent.get());

    set_config_string(kBaseConfigYaml);
    ASSERT_TRUE(StartAgent()) << "a fresh agent must be built and launched";

    // The singleton was replaced, so GlobalAgent() stops handing out the
    // dead instance.
    auto returned_impl = std::dynamic_pointer_cast<AgentImpl>(GlobalAgent());
    ASSERT_NE(returned_impl, nullptr) << "a fresh agent must be built, not a noop";
    EXPECT_NE(returned_impl.get(), dead_agent.get())
        << "a shut-down agent must never be reused";
    EXPECT_FALSE(returned_impl->isExiting());

    // The old agent stays shut down and inert.
    EXPECT_FALSE(dead_agent->Enable());
    EXPECT_TRUE(dead_agent->isExiting());
}

TEST_F(StartAgentTest, StartAgentEvictsShutdownGlobalAgentEvenWhenRebuildFails) {
    auto cfg = make_test_config_for_create_agent();
    auto dead_agent = install_mock_agent(cfg);
    dead_agent->Shutdown();
    set_global_agent(dead_agent);

    // check() fails on the empty application name, so no replacement is built.
    set_config_string(R"(
ApplicationName: ""
Collector:
  GrpcHost: 127.0.0.1
)");
    EXPECT_FALSE(StartAgent()) << "an invalid config must still fail the start";
    // The dead agent must be gone from the singleton regardless: GlobalAgent()
    // degrading to the noop agent is recoverable, handing out a shut-down
    // agent forever is not.
    EXPECT_EQ(std::dynamic_pointer_cast<AgentImpl>(GlobalAgent()), nullptr)
        << "the shut-down agent must be evicted from the global handle";
}

namespace {

// A GrpcAgent whose channel bring-up throws, failing the agent's ASYNC
// initialization (init_grpc_workers) after Start() already reported a
// successful launch — the window a synchronous Start() failure (which
// StartAgent() handles by not publishing) never enters.
class FailingChannelGrpcAgent : public TestableGrpcAgent {
public:
    using TestableGrpcAgent::TestableGrpcAgent;

protected:
    void create_stub(const std::shared_ptr<grpc::Channel>&) override {
        throw std::runtime_error("injected channel bring-up failure");
    }
};

// A span client that reports whether it still holds its transport, i.e.
// whether its channel has been closed.
class TransportProbeGrpcSpan : public TestableGrpcSpan {
public:
    using TestableGrpcSpan::TestableGrpcSpan;
    bool holdsTransport() const { return transport_.load() != nullptr; }
};

// Builds a shared agent whose init thread dies in openChannel(); waits for
// the failure to be recorded so the caller observes the terminal state.
// @p span_out, when given, receives the agent's span client.
std::shared_ptr<AgentImpl> make_init_failed_agent(const std::shared_ptr<Config>& cfg,
                                                  const AgentOptions& options = {},
                                                  TransportProbeGrpcSpan** span_out = nullptr) {
    auto grpc_agent = std::make_unique<FailingChannelGrpcAgent>(cfg);
    auto grpc_metadata = std::make_unique<TestableGrpcMetadata>(cfg);
    auto grpc_span = std::make_unique<TransportProbeGrpcSpan>(cfg);
    auto grpc_stat = std::make_unique<TestableGrpcStats>(cfg);
    grpc_agent->injectMockStubs();
    grpc_metadata->injectMockStubs();
    grpc_span->injectMockStubs();
    grpc_stat->injectMockStubs();
    if (span_out != nullptr) {
        *span_out = grpc_span.get();
    }

    auto agent = AgentImpl::createShared(
        cfg, std::move(grpc_agent), std::move(grpc_metadata),
        std::move(grpc_span), std::move(grpc_stat));
    agent->setOptions(options);
    EXPECT_TRUE(agent->Start()) << "the synchronous half of Start() must succeed";

    wait_for_condition([&] { return agent->initFailed(); }, std::chrono::seconds(3),
                       std::chrono::milliseconds(1));
    return agent;
}

}  // namespace

TEST_F(StartAgentTest, StartAgentReplacesInitFailedGlobalAgent) {
    auto cfg = make_test_config_for_create_agent();
    auto dead_agent = make_init_failed_agent(cfg);
    ASSERT_TRUE(dead_agent->initFailed());
    EXPECT_FALSE(dead_agent->Enable());
    EXPECT_FALSE(dead_agent->isExiting())
        << "an init failure must not require the agent to be exiting for replacement";
    set_global_agent(dead_agent);

    set_config_string(kBaseConfigYaml);
    ASSERT_TRUE(StartAgent()) << "a fresh agent must be built and launched";

    // The singleton was replaced, so GlobalAgent() stops handing out the
    // dead instance.
    auto returned_impl = std::dynamic_pointer_cast<AgentImpl>(GlobalAgent());
    ASSERT_NE(returned_impl, nullptr) << "a fresh agent must be built, not a noop";
    EXPECT_NE(returned_impl.get(), dead_agent.get())
        << "an init-failed agent must never be kept as the running agent";
    EXPECT_FALSE(returned_impl->initFailed());
    // The test still holds dead_agent, as a host's cached AgentPtr would:
    // replacement must tear it down rather than leave whatever its init
    // brought up running beside the successor until that reference dies.
    EXPECT_TRUE(dead_agent->isExiting())
        << "a replaced init-failed agent must be shut down, not just dropped";
}

// An init failure used to leave running whatever the bring-up had started,
// until a Shutdown(), a replacing StartAgent() or the last release: here the
// config-file watcher Start() launched, which kept reloading the dead agent's
// config (and the process-wide logger with it), and the channels opened so
// far. The failure now stops them itself, with no Shutdown().
TEST_F(StartAgentTest, InitFailureStopsWhatTheBringUpStarted) {
    write_watcher_config(1, "test-app", false);
    set_config_file_path(watcher_config_file_.string());
    struct ScopedPollInterval {
        ~ScopedPollInterval() { set_config_watcher_poll_interval(std::chrono::milliseconds(0)); }
    } reset_poll_interval;
    set_config_watcher_poll_interval(std::chrono::milliseconds(20));
    auto cfg = make_config();
    ASSERT_NE(cfg, nullptr);
    ASSERT_TRUE(cfg->enable_config_file_watcher);

    TransportProbeGrpcSpan* span = nullptr;
    auto agent = make_init_failed_agent(cfg, options_, &span);
    ASSERT_TRUE(agent->initFailed());
    ASSERT_FALSE(agent->isExiting()) << "nothing has shut the agent down";
    EXPECT_TRUE(wait_for_condition([&] { return !span->holdsTransport(); }, std::chrono::seconds(1)))
        << "the channels the failed bring-up opened must be closed";

    // As in ConfigFileWatcherReloadsChangesAndStopsPromptly: let the watcher
    // seed its mtime, then change the file with a clearly newer mtime.
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    std::error_code ec;
    const auto previous_mtime = std::filesystem::last_write_time(watcher_config_file_, ec);
    ASSERT_FALSE(ec);
    write_watcher_config(50, "test-app", false);
    std::filesystem::last_write_time(watcher_config_file_, previous_mtime + std::chrono::seconds(5), ec);
    ASSERT_FALSE(ec);
    EXPECT_FALSE(wait_for_condition([&] { return agent->getConfig()->sampling.counter_rate == 50; },
                                    std::chrono::milliseconds(500)))
        << "the config watcher of an init-failed agent kept reloading";
    agent->Shutdown();
}

TEST_F(StartAgentTest, ReplacingInitFailedAgentKeepsNewLogSink) {
    set_global_agent(make_init_failed_agent(make_test_config_for_create_agent()));

    std::atomic<int> marker_calls{0};
    options_.log_sink = [&](const char*, const char* message) {
        if (std::string_view(message).find("replacement-marker") != std::string_view::npos) {
            ++marker_calls;
        }
    };
    set_config_string(kBaseConfigYaml);

    ASSERT_TRUE(StartAgent());
    LOG_WARN("replacement-marker");
    EXPECT_EQ(marker_calls.load(), 1);
}

TEST_F(StartAgentTest, ReplacingInitFailedAgentAllowsShutdownFromTeardownLogSink) {
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    ASSERT_EXIT({
        // A regression must fail the child instead of hanging the test runner.
        alarm(5);
        ShutdownDeadlineGuard deadline_guard(std::chrono::milliseconds(30));
        auto old_agent = make_init_failed_agent(make_test_config_for_create_agent());
        if (!old_agent->initFailed()) _exit(2);
        set_global_agent(old_agent);

        std::atomic<bool> callback_returned{false};
        Logger::getInstance().setLogLevel("info");
        Logger::getInstance().setSink([&](const char*, const char* message) {
            if (std::string_view(message).find("close grpc workers done") != std::string_view::npos) {
                // Runs on the teardown thread while StartAgent holds the global lock.
                old_agent->Shutdown();
                callback_returned = true;
            }
        });
        set_config_string(kBaseConfigYaml);
        const bool started = StartAgent();
        const auto replacement = GlobalAgent();
        const bool replaced = replacement.get() != old_agent.get();
        replacement->Shutdown();
        _exit(started && replaced && old_agent->isExiting() && callback_returned ? 0 : 1);
    }, ::testing::ExitedWithCode(0), "");
}

// Shutdown() promises that no call into the sink is in flight once it returns,
// and that holds for every caller, not only the one that runs the teardown.
// Here StartAgent() is tearing the init-failed agent down when a host thread
// shuts the same agent down: that second Shutdown() must wait for the first
// teardown to release the sink, or a host freeing the sink's state right after
// it returns frees it under the teardown's own log line.
TEST_F(StartAgentTest, SecondShutdownWaitsForTheRunningTeardownsSinkCalls) {
    auto old_agent = make_init_failed_agent(make_test_config_for_create_agent());
    ASSERT_TRUE(old_agent->initFailed());
    set_global_agent(old_agent);

    std::atomic<bool> teardown_line{false};
    std::atomic<bool> second_returned{false};
    std::atomic<bool> returned_during_sink_call{false};
    Logger::getInstance().setLogLevel("info");
    Logger::getInstance().setSink([&](const char*, const char* message) {
        if (std::string_view(message).find("close grpc workers done") == std::string_view::npos ||
            teardown_line.exchange(true)) {
            return;
        }
        // Keep the teardown's line in flight: a Shutdown() that returns
        // meanwhile has returned with a call into the sink still running.
        wait_for_condition([&] { return second_returned.load(); }, std::chrono::milliseconds(300));
        returned_during_sink_call = second_returned.load();
    });
    std::thread second([&] {
        wait_for_condition([&] { return teardown_line.load(); }, std::chrono::seconds(5));
        old_agent->Shutdown();
        second_returned = true;
    });

    set_config_string(kBaseConfigYaml);
    EXPECT_TRUE(StartAgent());
    second.join();
    ASSERT_TRUE(teardown_line.load()) << "the replaced agent's teardown never logged its last line";
    EXPECT_FALSE(returned_during_sink_call.load())
        << "the second Shutdown() returned while the teardown was still calling the sink";
}

// A restart after Shutdown() must log like a first start. Shutdown() closes
// the logger, which bans the stdout fallback, and only a file logger lifted
// that again: the lines make_config() writes before it applies the new log
// settings — the very ones explaining a typo in the new config — were lost in
// a stdout-only setup, and StartAgent() failed without a word.
TEST_F(StartAgentTest, RestartAfterShutdownReportsConfigErrorsOnStdout) {
    // Clear any previous test's log file before shutdown closes the logger.
    Logger::getInstance().setFileLogger("", 0);
    auto agent = install_mock_agent(make_test_config_for_create_agent());
    agent->Shutdown();

    // A misspelled key leaves ApplicationName unset, which check() refuses.
    set_config_string(R"(
ApplicatonName: test-app
Collector:
  GrpcHost: 127.0.0.1
)");
    std::cout.flush();
    testing::internal::CaptureStdout();
    const bool started = StartAgent();
    std::cout.flush();
    const auto captured = testing::internal::GetCapturedStdout();
    EXPECT_FALSE(started);
    EXPECT_NE(captured.find("unknown config key 'ApplicatonName'"), std::string::npos)
        << "the cause of the failed restart never reached stdout:\n" << captured;
}

// The same closed logger hid StartAgent()'s own notice when it replaced an
// init-failed agent: shutting that agent down closed the logger first.
TEST_F(StartAgentTest, ReplacingInitFailedAgentReportsItOnStdout) {
    // Clear any previous test's log file before replacement shuts the agent down.
    Logger::getInstance().setFileLogger("", 0);
    set_global_agent(make_init_failed_agent(make_test_config_for_create_agent()));
    set_config_string(kBaseConfigYaml);
    std::cout.flush();
    testing::internal::CaptureStdout();
    const bool started = StartAgent();
    std::cout.flush();
    const auto captured = testing::internal::GetCapturedStdout();
    EXPECT_TRUE(started);
    EXPECT_NE(captured.find("global agent failed to initialize; replacing it with a new agent"),
              std::string::npos)
        << captured;
}

// What the logger generation guards: an agent's Shutdown() still tearing down
// when StartAgent() installs a successor with its own sink. The old agent's
// last teardown step, do_shutdown's Logger::shutdown(0, logger_generation),
// must leave the successor's sink alone; revision 0 makes the generation the
// only check there. The old agent here is one the singleton no longer holds,
// as its own Shutdown() leaves it, and its whole teardown runs after the
// successor started, the latest that last step can come. An init-failed agent
// cannot stand in for it: StartAgent() shuts that one down before installing
// the new sink, so its later Shutdown() returns at once and never gets there.
TEST_F(StartAgentTest, RetainedAgentShutDownAfterReplacementKeepsNewLogSink) {
    auto old_agent = make_test_agent(make_test_config_for_create_agent());
    wait_agent_enabled(old_agent);
    ASSERT_FALSE(old_agent->isExiting());

    std::atomic<int> marker_calls{0};
    options_.log_sink = [&](const char*, const char* message) {
        if (std::string_view(message).find("replacement-marker") != std::string_view::npos) {
            ++marker_calls;
        }
    };
    set_config_string(kBaseConfigYaml);
    ASSERT_TRUE(StartAgent());
    auto replacement = GlobalAgent();
    ASSERT_NE(replacement.get(), old_agent.get());
    LOG_WARN("replacement-marker-before");
    old_agent->Shutdown();
    ASSERT_TRUE(old_agent->isExiting()) << "the old agent's teardown must have run";
    LOG_WARN("replacement-marker-after");
    EXPECT_EQ(GlobalAgent(), replacement);
    EXPECT_EQ(marker_calls.load(), 2) << "the old agent's teardown must not close its successor's sink";

    const auto reloaded = ReloadAgentConfig(
        std::string(kBaseConfigYaml) + "\nLog:\n  FilePath: " + log_file_.string() + "\n");
    ASSERT_TRUE(reloaded.ok()) << reloaded.message;
    LOG_WARN("replacement-marker-after-reload");
    EXPECT_EQ(marker_calls.load(), 3);
    replacement->Shutdown();
    LOG_WARN("replacement-marker-after-current-shutdown");
    EXPECT_EQ(marker_calls.load(), 3) << "the owning agent must still clear its sink after reload";
}

TEST_F(StartAgentTest, OldTeardownDoesNotCloseNewLogSink) {
    ShutdownDeadlineGuard deadline_guard(std::chrono::milliseconds(30));
    WedgedRegisterGrpcAgent* wedged = nullptr;
    auto old_agent = make_wedged_agent(make_test_config(), &wedged);
    old_agent->Shutdown();
    std::weak_ptr<AgentImpl> old_weak = old_agent;
    old_agent.reset();

    std::atomic<int> marker_calls{0};
    options_.log_sink = [&](const char*, const char* message) {
        if (std::string_view(message).find("new-agent-marker") != std::string_view::npos) {
            ++marker_calls;
        }
    };
    set_config_string(kBaseConfigYaml);
    ASSERT_TRUE(StartAgent());

    LOG_WARN("new-agent-marker-before");
    wedged->release();
    ASSERT_TRUE(wait_for_condition([&] { return old_weak.expired(); }, std::chrono::seconds(5)));
    LOG_WARN("new-agent-marker-after");
    EXPECT_EQ(marker_calls.load(), 2);
}

TEST_F(StartAgentTest, ReloadConfigAppliesMultipleTimes) {
    // 1. Install a mock agent
    auto cfg = make_test_config_for_create_agent();
    auto agent = install_mock_agent(cfg);
    ASSERT_TRUE(agent->Enable());
    EXPECT_EQ(agent->getConfig()->sampling.counter_rate, 1);

    // 2. First reload: change counter rate to 10
    std::string config_v2 = R"(
ApplicationName: test-app
AgentName: test-agent-name
Enable: true
Collector:
  GrpcHost: 127.0.0.1
  GrpcAgentPort: 9991
  GrpcSpanPort: 9993
  GrpcStatPort: 9992
Sampling:
  Type: COUNTER
  CounterRate: 10
)";
    set_config_string(config_v2);
    auto cfg_v2 = make_config(agent->getConfig());
    ASSERT_NE(cfg_v2, nullptr);
    agent->reloadConfig(cfg_v2);
    EXPECT_EQ(agent->getConfig()->sampling.counter_rate, 10);

    // 3. Second reload: change counter rate to 100
    std::string config_v3 = R"(
ApplicationName: test-app
AgentName: test-agent-name
Enable: true
Collector:
  GrpcHost: 127.0.0.1
  GrpcAgentPort: 9991
  GrpcSpanPort: 9993
  GrpcStatPort: 9992
Sampling:
  Type: COUNTER
  CounterRate: 100
)";
    set_config_string(config_v3);
    auto cfg_v3 = make_config(agent->getConfig());
    ASSERT_NE(cfg_v3, nullptr);
    agent->reloadConfig(cfg_v3);
    EXPECT_EQ(agent->getConfig()->sampling.counter_rate, 100);
}

// Environment variables seed only the initial config. When make_config() is
// handed the running config (a reload), it must NOT re-read them, so a value
// set only via env can never override the running config on reload.
TEST_F(StartAgentTest, MakeConfigRetainsNonReloadableFieldsOverEnvOnReload) {
    // First load (no old config): the env var IS applied.
    // env::APPLICATION_NAME is only the suffix; the agent reads "<prefix>_<suffix>".
    const std::string app_name_env = std::string(env::DEFAULT_PREFIX) + "_" + env::APPLICATION_NAME;
    setenv(app_name_env.c_str(), "env-app-name", 1);
    auto cfg_initial = make_config();
    ASSERT_NE(cfg_initial, nullptr);
    const auto app_name_initial = cfg_initial->app_name_;

    // Rebuild for a reload: ApplicationName is not reloadable, so the env var
    // is skipped for it and the identity is retained from the running config
    // (reloadable fields do keep taking env overrides, see the next test).
    auto running_cfg = make_test_config();
    auto cfg_reload = make_config(running_cfg);
    ASSERT_NE(cfg_reload, nullptr);

    unsetenv(app_name_env.c_str());

    EXPECT_EQ(app_name_initial, "env-app-name")
        << "env var should seed the initial config";
    EXPECT_EQ(cfg_reload->app_name_, running_cfg->app_name_)
        << "reload must retain the running app name; the env var is non-reloadable";
}

// Env-sourced values still survive reloads: the reload config is seeded from
// the running config (which absorbed the env overrides at first load), so an
// env-forced debug level does not silently revert when an unrelated file
// setting changes — as long as the file does not set the key itself.
TEST_F(StartAgentTest, MakeConfigKeepsEnvSeededLogLevelOnReload) {
    const std::string log_level_env = std::string(env::DEFAULT_PREFIX) + "_" + env::LOG_LEVEL;
    setenv(log_level_env.c_str(), "debug", 1);
    auto cfg_initial = make_config();
    unsetenv(log_level_env.c_str());
    ASSERT_NE(cfg_initial, nullptr);
    ASSERT_EQ(cfg_initial->log.level, "debug");

    // Rebuild for a reload with an empty config string: the level is inherited
    // from the running config, not reset to the "info" default.
    auto cfg_reload = make_config(cfg_initial);
    ASSERT_NE(cfg_reload, nullptr);
    EXPECT_EQ(cfg_reload->log.level, "debug")
        << "env-seeded log settings must survive a config rebuild for reload";
}

// --- ReloadAgentConfig() ---

namespace {

// Sets environment variables for one test and removes them again.
class ScopedEnv {
public:
    ScopedEnv() = default;
    ScopedEnv(const ScopedEnv&) = delete;
    ScopedEnv& operator=(const ScopedEnv&) = delete;
    ~ScopedEnv() {
        for (const auto& name : names_) {
            unsetenv(name.c_str());
        }
    }
    void set(const std::string& name, const std::string& value) {
        setenv(name.c_str(), value.c_str(), 1);
        names_.push_back(name);
    }

private:
    std::vector<std::string> names_;
};

// A prefix of its own, so a variable set here can never leak into the
// default-prefixed environment other tests read.
constexpr const char* kReloadEnvPrefix = "PINPOINT_CPP_RELOAD_TEST";

std::string reload_env(const char* suffix) {
    return std::string(kReloadEnvPrefix) + "_" + suffix;
}

}  // namespace

class ReloadAgentConfigTest : public StartAgentTest {
protected:
    // The running agent the way StartAgent() builds it: make_config() from
    // the options, and the same options stored on the agent, so
    // ReloadAgentConfig() resolves against them.
    std::shared_ptr<AgentImpl> start_reloadable_agent(std::string_view yaml = kBaseConfigYaml) {
        options_.env_prefix = kReloadEnvPrefix;
        set_config_string(yaml);
        auto cfg = make_config();
        EXPECT_NE(cfg, nullptr);
        return install_mock_agent(cfg, options_);
    }

    // kBaseConfigYaml with `extra` appended.
    static std::string base_yaml_with(std::string_view extra) {
        return std::string(kBaseConfigYaml) + std::string(extra);
    }

    // Destroyed after TearDown() has shut the agent down, so no agent thread
    // reads the environment while it is being changed back.
    ScopedEnv scoped_env_;
};

TEST_F(ReloadAgentConfigTest, AppliesReloadableFieldsToNewSpansOnly) {
    auto agent = start_reloadable_agent();
    ASSERT_TRUE(agent->Enable());
    const auto before = agent->getConfig();
    auto in_flight = agent->NewSpan("reload.before", "/reload-excluded");
    ASSERT_TRUE(in_flight->IsSampled());

    const auto result = ReloadAgentConfig(base_yaml_with(R"(
Span:
  MaxEventSequence: 64
Http:
  Server:
    ExcludeUrl: [/reload-excluded]
)"));
    ASSERT_TRUE(result.ok()) << result.message;
    EXPECT_EQ(result.status, ConfigReloadResult::Status::kApplied);
    EXPECT_TRUE(result.restart_required.empty());
    EXPECT_TRUE(result.message.empty());

    const auto after = agent->getConfig();
    EXPECT_EQ(after->revision, before->revision + 1);
    EXPECT_EQ(after->span.max_event_sequence, 64);
    EXPECT_EQ(agent->getAgentId(), before->agent_id_) << "the agent keeps its identity";

    auto excluded = agent->NewSpan("reload.after", "/reload-excluded");
    EXPECT_FALSE(excluded->IsSampled()) << "the reloaded ExcludeUrl applies to new spans";
    excluded->EndSpan();
    auto fresh = agent->NewSpan("reload.after", "/other");
    ASSERT_TRUE(fresh->IsSampled());
    EXPECT_EQ(fresh->GetConfigRevision(), after->revision);
    EXPECT_EQ(fresh->GetConfigSnapshot().max_event_sequence, 64);
    fresh->EndSpan();

    EXPECT_EQ(in_flight->GetConfigRevision(), before->revision)
        << "a span in flight keeps the generation it started with";
    EXPECT_EQ(in_flight->GetConfigSnapshot().max_event_sequence,
              before->span.max_event_sequence);
    in_flight->EndSpan();
}

TEST_F(ReloadAgentConfigTest, RetainsAndReportsNonReloadableFields) {
    auto agent = start_reloadable_agent();
    ASSERT_TRUE(agent->Enable());

    const auto result = ReloadAgentConfig(R"(
ApplicationName: renamed-app
AgentName: test-agent-name
UidVersion: v3
Collector:
  GrpcHost: collector.elsewhere
  GrpcAgentPort: 9991
  GrpcSpanPort: 9993
  GrpcStatPort: 9992
Sampling:
  Type: COUNTER
  CounterRate: 7
)");
    ASSERT_TRUE(result.ok()) << result.message;
    EXPECT_EQ(result.restart_required,
              (std::vector<std::string>{"ApplicationName", "Collector.Host"}))
        << "reported by YAML path even when the YAML used the GrpcHost alias";

    EXPECT_EQ(agent->getAppName(), "test-app");
    EXPECT_EQ(agent->getConfig()->app_name_, "test-app");
    EXPECT_EQ(agent->getConfig()->collector.host, "127.0.0.1");
    EXPECT_EQ(agent->getConfig()->sampling.counter_rate, 7) << "the reloadable part still applies";
}

TEST_F(ReloadAgentConfigTest, EnvironmentOutranksTheReloadedYaml) {
    scoped_env_.set(reload_env(env::SAMPLING_COUNTER_RATE), "3");
    // The agent's own prefix is used: a default-prefixed variable is not.
    scoped_env_.set(std::string(env::DEFAULT_PREFIX) + "_" + env::SAMPLING_NEW_THROUGHPUT, "99");
    auto agent = start_reloadable_agent();
    ASSERT_TRUE(agent->Enable());
    ASSERT_EQ(agent->getConfig()->sampling.counter_rate, 3);

    const auto result = ReloadAgentConfig(R"(
ApplicationName: test-app
AgentName: test-agent-name
UidVersion: v3
Collector:
  GrpcHost: 127.0.0.1
  GrpcAgentPort: 9991
  GrpcSpanPort: 9993
  GrpcStatPort: 9992
Sampling:
  Type: COUNTER
  CounterRate: 50
  NewThroughput: 20
)");
    ASSERT_TRUE(result.ok()) << result.message;
    EXPECT_EQ(agent->getConfig()->sampling.counter_rate, 3)
        << "<prefix>_SAMPLING_COUNTER_RATE still outranks the YAML";
    EXPECT_EQ(agent->getConfig()->sampling.new_throughput, 20)
        << "a key only the YAML sets applies, and another prefix's variable does not";
}

TEST_F(ReloadAgentConfigTest, RefusesInvalidInputWithoutChange) {
    auto agent = start_reloadable_agent();
    ASSERT_TRUE(agent->Enable());
    const auto before = agent->getConfig();

    using Status = ConfigReloadResult::Status;
    const struct {
        std::string yaml;
        Status status;
    } cases[] = {
        {"Sampling: [1, 2", Status::kInvalidYaml},
        {"- not\n- a mapping\n", Status::kInvalidYaml},
        {base_yaml_with("Span:\n  MaxEventDepth: deep\n"), Status::kInvalidConfig},
        // Complete enough to parse, not to start an agent: no ApplicationName.
        {"Collector:\n  GrpcHost: 127.0.0.1\nSampling:\n  CounterRate: 50\n", Status::kInvalidConfig},
    };
    for (const auto& c : cases) {
        const auto result = ReloadAgentConfig(c.yaml);
        EXPECT_EQ(result.status, c.status) << c.yaml;
        EXPECT_FALSE(result.ok()) << c.yaml;
        EXPECT_FALSE(result.message.empty()) << c.yaml;
        EXPECT_TRUE(result.restart_required.empty()) << c.yaml;
        EXPECT_EQ(agent->getConfig().get(), before.get())
            << "a refused reload must publish nothing: " << c.yaml;
    }
}

TEST_F(ReloadAgentConfigTest, RefusesWithoutARunningAgent) {
    using Status = ConfigReloadResult::Status;

    // Never started.
    auto never_started = ReloadAgentConfig(kBaseConfigYaml);
    EXPECT_EQ(never_started.status, Status::kNoAgent);
    EXPECT_FALSE(never_started.message.empty());

    // StartAgent() failed: check() rejects the empty application name.
    set_config_string("ApplicationName: \"\"\nCollector:\n  GrpcHost: 127.0.0.1\n");
    ASSERT_FALSE(StartAgent());
    EXPECT_EQ(ReloadAgentConfig(kBaseConfigYaml).status, Status::kNoAgent);

    // Shut down: Shutdown() unpublishes the global agent.
    auto agent = start_reloadable_agent();
    ASSERT_TRUE(agent->Enable());
    agent->Shutdown();
    EXPECT_EQ(ReloadAgentConfig(kBaseConfigYaml).status, Status::kNoAgent);

    // A shut-down agent left installed (see StartAgentReplacesShutdownGlobalAgent)
    // is refused, not reloaded, and refusing evicts nothing.
    set_global_agent(agent);
    const auto dead_config = agent->getConfig();
    EXPECT_EQ(ReloadAgentConfig(kBaseConfigYaml).status, Status::kNoAgent);
    EXPECT_EQ(agent->getConfig().get(), dead_config.get());
    EXPECT_EQ(std::dynamic_pointer_cast<AgentImpl>(GlobalAgent()).get(), agent.get());
    reset_global_agent();
}

TEST_F(ReloadAgentConfigTest, RefusesAnAgentWhoseInitializationFailed) {
    auto dead_agent = make_init_failed_agent(make_test_config_for_create_agent());
    ASSERT_TRUE(dead_agent->initFailed());
    set_global_agent(dead_agent);
    const auto dead_config = dead_agent->getConfig();

    const auto result = ReloadAgentConfig(kBaseConfigYaml);
    EXPECT_EQ(result.status, ConfigReloadResult::Status::kNoAgent);
    EXPECT_EQ(dead_agent->getConfig().get(), dead_config.get());
}

// Shutdown() unpublishes the agent under the global lock but marks it as
// shutting down only after releasing it; a reload that takes the lock in that
// instant must still be refused, or it would reconfigure the process-wide
// logger for an agent that is already gone. Reproduced deterministically by
// unpublishing without Shutdown().
TEST_F(ReloadAgentConfigTest, RefusesAnAgentThatIsNoLongerPublished) {
    auto agent = start_reloadable_agent();
    ASSERT_TRUE(agent->Enable());
    const auto before = agent->getConfig();

    reset_global_agent();
    const auto result = agent->reloadConfigFromYaml(base_yaml_with("Span:\n  MaxEventSequence: 64\n"));
    EXPECT_EQ(result.status, ConfigReloadResult::Status::kNoAgent);
    EXPECT_FALSE(result.message.empty());
    EXPECT_EQ(agent->getConfig().get(), before.get());

    // Unpublished, so TearDown() cannot reach it.
    agent->Shutdown();
}

// StartAgent()'s precedence: a config file replaces the YAML wholesale, so a
// YAML reload would silently read the file instead. Refused up front.
TEST_F(ReloadAgentConfigTest, RefusesWhileAConfigFileIsTheSource) {
    write_watcher_config(1, "test-app", false, /*enable_watcher=*/false);
    set_config_file_path(watcher_config_file_.string());
    auto cfg = make_config();
    ASSERT_NE(cfg, nullptr);
    auto agent = install_mock_agent(cfg, options_);
    ASSERT_TRUE(agent->Enable());
    const auto before = agent->getConfig();

    const auto result = ReloadAgentConfig(base_yaml_with("Span:\n  MaxEventSequence: 64\n"));
    EXPECT_EQ(result.status, ConfigReloadResult::Status::kConfigFileActive);
    EXPECT_NE(result.message.find(watcher_config_file_.string()), std::string::npos)
        << result.message;
    EXPECT_EQ(agent->getConfig().get(), before.get());
}

// The LogSink contract lets the sink call into the agent. A ReloadAgentConfig()
// from a line a reload logs is refused rather than deadlocking on the reload
// lock its own thread holds, and the outer reload still applies.
TEST_F(ReloadAgentConfigTest, LogSinkCanCallReloadAgentConfigDuringAReload) {
    auto agent = start_reloadable_agent();
    ASSERT_TRUE(agent->Enable());

    bool nested_called = false;
    ConfigReloadResult nested;
    Logger::getInstance().setSink([&](const char*, const char* message) {
        if (!nested_called &&
            std::string_view(message).find("resolved agent identity") != std::string_view::npos) {
            nested_called = true;
            nested = ReloadAgentConfig(kBaseConfigYaml);
        }
    });
    const auto result = ReloadAgentConfig(base_yaml_with("Span:\n  MaxEventSequence: 64\n"));
    Logger::getInstance().setSink({});

    EXPECT_TRUE(result.ok()) << result.message;
    ASSERT_TRUE(nested_called);
    EXPECT_EQ(nested.status, ConfigReloadResult::Status::kError) << nested.message;
    EXPECT_EQ(agent->getConfig()->span.max_event_sequence, 64);
}

TEST_F(ReloadAgentConfigTest, LogSinkCanShutdownDuringAReload) {
    auto agent = start_reloadable_agent();
    ASSERT_TRUE(agent->Enable());

    bool shutdown_called = false;
    Logger::getInstance().setSink([&](const char*, const char* message) {
        if (!shutdown_called &&
            std::string_view(message).find("resolved agent identity") != std::string_view::npos) {
            shutdown_called = true;
            GlobalAgent()->Shutdown();
        }
    });
    ReloadAgentConfig(base_yaml_with("Span:\n  MaxEventSequence: 64\n"));
    Logger::getInstance().setSink({});

    EXPECT_TRUE(shutdown_called);
    EXPECT_TRUE(agent->isExiting());
    EXPECT_EQ(std::dynamic_pointer_cast<AgentImpl>(GlobalAgent()), nullptr);
}

// Request threads keep creating spans through GlobalAgent() while two control
// threads reload. Every span sees one consistent generation, never an older
// one than its thread saw before, and the reloads serialize: each gets its own
// revision, none is lost.
TEST_F(ReloadAgentConfigTest, ConcurrentReloadsAndSpanCreation) {
    auto agent = start_reloadable_agent();
    ASSERT_TRUE(agent->Enable());
    const int64_t first_revision = agent->getConfig()->revision;

    // Two configurations that differ in the sampler, the URL filter and the
    // header recorders, so every reload rebuilds them. Log.Level keeps the
    // per-reload config dump out of the test output.
    const std::string yaml_a = base_yaml_with(R"(
Log:
  Level: warn
Http:
  Server:
    RecordRequestHeader: [X-Reload-A]
)");
    const std::string yaml_b = base_yaml_with(R"(
Log:
  Level: warn
Sampling:
  NewThroughput: 100000
Http:
  Server:
    ExcludeUrl: [/never-requested]
    RecordRequestHeader: [X-Reload-B]
)");

    std::atomic<bool> stop{false};
    std::atomic<int> sampled_spans{0};
    std::atomic<bool> revision_went_back{false};
    std::vector<std::thread> request_threads;
    for (int t = 0; t < 4; ++t) {
        request_threads.emplace_back([&] {
            int64_t last_revision = 0;
            while (!stop.load(std::memory_order_relaxed)) {
                auto span = GlobalAgent()->NewSpan("reload.concurrent", "/concurrent");
                if (span->IsSampled()) {
                    const int64_t revision = span->GetConfigRevision();
                    if (revision < last_revision) {
                        revision_went_back = true;
                    }
                    last_revision = revision;
                    auto* event = span->NewSpanEvent("reload.work");
                    event->SetAnnotation(ANNOTATION_API, std::string_view("value"));
                    event->EndEvent();
                    sampled_spans.fetch_add(1, std::memory_order_relaxed);
                }
                span->EndSpan();
            }
        });
    }

    constexpr int kReloadsPerThread = 100;
    std::atomic<int> failed_reloads{0};
    std::vector<std::thread> reload_threads;
    for (int t = 0; t < 2; ++t) {
        reload_threads.emplace_back([&, t] {
            for (int i = 0; i < kReloadsPerThread; ++i) {
                if (!ReloadAgentConfig((i + t) % 2 ? yaml_a : yaml_b).ok()) {
                    failed_reloads.fetch_add(1);
                }
            }
        });
    }
    for (auto& thread : reload_threads) {
        thread.join();
    }
    stop = true;
    for (auto& thread : request_threads) {
        thread.join();
    }

    EXPECT_EQ(failed_reloads.load(), 0);
    EXPECT_EQ(agent->getConfig()->revision, first_revision + 2 * kReloadsPerThread)
        << "every reload must publish its own generation";
    EXPECT_FALSE(revision_went_back) << "a thread must never see an older generation again";
    EXPECT_GT(sampled_spans.load(), 0);
}

// The config-file watcher builds from the running config too, so it must not
// interleave with ReloadAgentConfig(): every reload either path applies gets
// its own revision. The two only meet when the watched file came from
// <prefix>_CONFIG_FILE and the variable is gone by the time
// ReloadAgentConfig() resolves the source; the watcher keeps its path.
TEST_F(ReloadAgentConfigTest, SerializedWithTheConfigFileWatcher) {
    struct ScopedPollInterval {
        ~ScopedPollInterval() { set_config_watcher_poll_interval(std::chrono::milliseconds(0)); }
    } reset_poll_interval;
    set_config_watcher_poll_interval(std::chrono::milliseconds(2));

    write_watcher_config(1, "test-app", false);
    options_.env_prefix = kReloadEnvPrefix;
    setenv(reload_env(env::CONFIG_FILE).c_str(), watcher_config_file_.string().c_str(), 1);
    auto cfg = make_config();
    ASSERT_NE(cfg, nullptr);
    ASSERT_TRUE(cfg->enable_config_file_watcher);
    auto agent = install_mock_agent(cfg, options_);
    unsetenv(reload_env(env::CONFIG_FILE).c_str());
    ASSERT_TRUE(agent->Enable());
    const int64_t first_revision = agent->getConfig()->revision;

    std::atomic<int> reload_lines{0};
    Logger::getInstance().setSink([&](const char*, const char* message) {
        if (std::string_view(message).find("agent config reloaded") != std::string_view::npos) {
            reload_lines.fetch_add(1);
        }
    });

    std::error_code ec;
    const auto base_mtime = std::filesystem::last_write_time(watcher_config_file_, ec);
    ASSERT_FALSE(ec);
    std::thread toucher([&] {
        for (int i = 1; i <= 20; ++i) {
            std::error_code touch_ec;
            std::filesystem::last_write_time(watcher_config_file_,
                                             base_mtime + std::chrono::seconds(i), touch_ec);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    });
    int applied = 0;
    for (int i = 0; i < 20; ++i) {
        applied += ReloadAgentConfig(base_yaml_with(i % 2 ? "Span:\n  MaxEventSequence: 64\n" : ""))
                       .ok() ? 1 : 0;
    }
    toucher.join();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    // Shutdown() joins the watcher: no reload can run past this point.
    agent->Shutdown();
    Logger::getInstance().setSink({});

    EXPECT_EQ(applied, 20);
    EXPECT_GT(reload_lines.load(), applied) << "the watcher must have reloaded too";
    EXPECT_EQ(agent->getConfig()->revision, first_revision + reload_lines.load())
        << "a revision was reused or a reload lost";
}


// The cache* APIs return 0 until the boot AgentInfo registration enables the
// agent, so each test must wait for enablement first.
static void wait_cache_test_agent_enabled(const std::shared_ptr<AgentImpl>& agent) {
    ASSERT_TRUE(wait_for_condition([&] { return agent->Enable(); }, std::chrono::seconds(3)));
}

TEST(AgentImplCacheSizeTest, ApiCacheEvictionMintsFreshId) {
    auto cfg = make_test_config();
    auto agent = make_test_agent(cfg, 1);
    wait_cache_test_agent_enabled(agent);

    const int32_t first = agent->cacheApi("api.one", 100);
    EXPECT_GT(first, 0);
    // While resident, the same key keeps its id.
    EXPECT_EQ(agent->cacheApi("api.one", 100), first);

    // A second key evicts the first from the capacity-1 cache.
    const int32_t second = agent->cacheApi("api.two", 100);
    EXPECT_NE(second, first);

    // The evicted key is re-registered under a freshly minted id, so the
    // collector receives its metadata again.
    const int32_t reissued = agent->cacheApi("api.one", 100);
    EXPECT_NE(reissued, first);
    EXPECT_NE(reissued, second);

    agent->Shutdown();
}

TEST(AgentImplCacheSizeTest, ErrorAndSqlCacheEvictionMintsFreshIds) {
    auto cfg = make_test_config();
    cfg->sql.cache_size = 1;  // the SQL caches are sized by the config
    auto agent = make_test_agent(cfg, 1);
    wait_cache_test_agent_enabled(agent);

    const int32_t first_error = agent->cacheError("ErrorOne");
    agent->cacheError("ErrorTwo");
    EXPECT_NE(agent->cacheError("ErrorOne"), first_error);

    const int32_t first_sql = agent->cacheSql("SELECT 1");
    agent->cacheSql("SELECT 2");
    EXPECT_NE(agent->cacheSql("SELECT 1"), first_sql);

    agent->Shutdown();
}

// Sql.CacheSize must be the capacity the ctor gives the SQL caches, and only
// those: with the ctor parameter left at its default, the api cache keeps its
// entries while a capacity-1 SQL id cache evicts and reissues, and the raw
// cache (same capacity) re-normalizes the statement it just evicted.
TEST(AgentImplCacheSizeTest, SqlCacheSizeConfigSizesOnlyTheSqlCaches) {
    auto cfg = make_test_config();
    cfg->sql.cache_size = 1;
    auto agent = make_test_agent(cfg);
    wait_cache_test_agent_enabled(agent);

    const int32_t first_sql = agent->cacheSql("SELECT 1");
    ASSERT_GT(first_sql, 0);
    agent->cacheSql("SELECT 2");
    EXPECT_NE(agent->cacheSql("SELECT 1"), first_sql)
        << "a capacity-1 SQL id cache must have evicted the first statement";

    constexpr std::string_view raw_one = "SELECT * FROM t WHERE id = 1";
    constexpr std::string_view raw_two = "SELECT * FROM t WHERE id = 2";
    auto first = agent->prepareSql(raw_one, SqlMetaMode::Id);
    ASSERT_TRUE(first.has_value());
    ASSERT_TRUE(agent->prepareSql(raw_two, SqlMetaMode::Id).has_value());
    auto again = agent->prepareSql(raw_one, SqlMetaMode::Id);
    ASSERT_TRUE(again.has_value());
    EXPECT_NE(first->sql, again->sql)
        << "a capacity-1 raw cache must have evicted the first statement";

    const int32_t first_api = agent->cacheApi("api.one", 100);
    ASSERT_GT(first_api, 0);
    agent->cacheApi("api.two", 100);
    EXPECT_EQ(agent->cacheApi("api.one", 100), first_api)
        << "the api cache keeps its default capacity";

    agent->Shutdown();
}

TEST(AgentImplCacheSizeTest, DefaultCacheSizeKeepsIdsStable) {
    auto cfg = make_test_config();
    auto agent = make_test_agent(cfg);
    wait_cache_test_agent_enabled(agent);

    const int32_t first = agent->cacheApi("api.one", 100);
    EXPECT_GT(first, 0);
    agent->cacheApi("api.two", 100);
    EXPECT_EQ(agent->cacheApi("api.one", 100), first)
        << "with the production capacity no eviction may happen for two keys";

    agent->Shutdown();
}

}  // namespace pinpoint
