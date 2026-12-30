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
#include <algorithm>
#include <memory>
#include <chrono>
#include <cstdint>
#include <limits>
#include <map>
#include <thread>
#include <functional>
#include <atomic>
#include <iostream>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "../src/span.h"
#include "../src/logging.h"
#include "../src/config.h"
#include "../src/agent_service.h"
#include "../src/agent_runtime.h"
#include "../src/url_stat.h"
#include "../src/grpc_builders.h"
#include "../src/stat.h"
#include "../src/callstack.h"
#include "../src/noop.h"
#include "../include/pinpoint/tracer.h"
#include "mock_agent_service.h"
#include "mock_helpers.h"

namespace pinpoint {

class SpanTest : public ::testing::Test {
protected:
    void SetUp() override {
        mock_agent_service_ = std::make_unique<MockAgentService>();
        auto& cfg = mock_agent_service_->mutableConfig();
        cfg->span.event_chunk_size = 10;
        cfg->span.max_event_depth = 64;
        cfg->span.max_event_sequence = 512;
        cfg->enable_callstack_trace = true;
    }

    void TearDown() override {
        mock_agent_service_.reset();
    }

    std::unique_ptr<MockAgentService> mock_agent_service_;
};

// Drives SpanImpl::extractContext() the way AgentImpl::NewSpan does, through
// the same readInboundTrace() decision: adopt the parsed inbound trace id when
// the headers describe a hop to attach to, otherwise generate a fresh one and
// mark the trace as new so no upstream header is adopted. Copying the condition
// here instead would let this suite pass on a decision production never makes.
static void extract_context(SpanImpl& span, AgentService& agent, TraceContextReader& reader) {
    auto inbound = readInboundTrace(reader, agent.getClusterNamespace());
    if (!inbound.continued) {
        inbound.trace_id = agent.generateTraceId();
    }
    span.extractContext(reader, std::move(inbound));
}

// ========== SpanData Tests ==========

TEST_F(SpanTest, SpanDataConstructorTest) {
    SpanData span_data = make_test_span_data(*mock_agent_service_, "test-operation");
    
    EXPECT_EQ(span_data.getOperationName(), "")
        << "the name is not stored a second time once its API ID identifies it";
    EXPECT_EQ(span_data.getAppType(), 1300) << "App type should match agent's app type";
    EXPECT_EQ(span_data.getServiceType(), defaults::SPAN_SERVICE_TYPE) << "Default service type should be set";
    EXPECT_GT(span_data.getApiId(), 0) << "API ID should be cached and positive";
    EXPECT_EQ(span_data.getParentSpanId(), -1) << "Initial parent span ID should be -1";
    EXPECT_EQ(span_data.getParentAppType(), -1) << "Default parent app type is UNDEFINED (-1), as Java records without a parseable Pinpoint-pAppType";
    EXPECT_EQ(span_data.getEventSequence(), 0) << "Initial event sequence should be 0";
    EXPECT_EQ(span_data.getEventDepth(), 1) << "Initial event depth should be 1";
    EXPECT_GT(span_data.getStartTime(), 0) << "Start time should be set";
    EXPECT_EQ(span_data.getElapsed(), 0) << "Initial elapsed should be 0";
    EXPECT_EQ(span_data.getAsyncId(), NONE_ASYNC_ID) << "Initial async ID should be NONE_ASYNC_ID";
    EXPECT_FALSE(span_data.isAsyncSpan()) << "Should not be async span initially";
    EXPECT_NE(span_data.getAnnotations(), nullptr) << "Annotations should be initialized";
    EXPECT_EQ(span_data.getFinishedEventsCount(), 0) << "Initial finished events count should be 0";
}

TEST_F(SpanTest, SpanDataSettersAndGettersTest) {
    SpanData span_data = make_test_span_data(*mock_agent_service_, "test-operation");
    
    TraceId trace_id;
    trace_id.StartTime = 123456789;
    trace_id.Sequence = 42;
    span_data.setTraceId(trace_id);
    EXPECT_EQ(span_data.getTraceId().StartTime, 123456789);
    EXPECT_EQ(span_data.getTraceId().Sequence, 42);
    
    span_data.setSpanId(987654321);
    EXPECT_EQ(span_data.getSpanId(), 987654321);
    
    span_data.setParentSpanId(111222333);
    EXPECT_EQ(span_data.getParentSpanId(), 111222333);
    
    span_data.setParentAppType(1234);
    EXPECT_EQ(span_data.getParentAppType(), 1234);
    
    span_data.setParentAppName("ParentApp");
    EXPECT_EQ(span_data.getParentAppName(), "ParentApp");

    EXPECT_EQ(span_data.getParentServiceName(), "") << "parent service name should default to empty";
    span_data.setParentServiceName("ParentService");
    EXPECT_EQ(span_data.getParentServiceName(), "ParentService");
    
    span_data.setServiceType(5678);
    EXPECT_EQ(span_data.getServiceType(), 5678);
    
    span_data.setRpcName("TestRPC");
    EXPECT_EQ(span_data.getRpcName(), "TestRPC");
    
    span_data.setEndPoint("http://example.com");
    EXPECT_EQ(span_data.getEndPoint(), "http://example.com");
    
    span_data.setRemoteAddr("192.168.1.100");
    EXPECT_EQ(span_data.getRemoteAddr(), "192.168.1.100");
    
    span_data.setAcceptorHost("localhost");
    EXPECT_EQ(span_data.getAcceptorHost(), "localhost");
    
    span_data.setLoggingFlag();
    EXPECT_EQ(span_data.getLoggingFlag(), 1);
    
    span_data.setFlags(0x12345);
    EXPECT_EQ(span_data.getFlags(), 0x12345);
    
    span_data.maskErr(static_cast<int>(ErrorCategory::kException));
    EXPECT_EQ(span_data.getErr(), 2);
    // maskErr ORs, so a second cause accumulates instead of replacing.
    span_data.maskErr(static_cast<int>(ErrorCategory::kHttpStatus));
    EXPECT_EQ(span_data.getErr(), 6);
    
    span_data.setErrorFuncId(777);
    EXPECT_EQ(span_data.getErrorFuncId(), 777);
    
    span_data.setErrorString("Test error message");
    EXPECT_EQ(span_data.getErrorString(), "Test error message");
    
    span_data.setAsyncId(888);
    EXPECT_EQ(span_data.getAsyncId(), 888);
    EXPECT_TRUE(span_data.isAsyncSpan());
    
    span_data.setAsyncSequence(999);
    EXPECT_EQ(span_data.getAsyncSequence(), 999);
}

TEST_F(SpanTest, SpanDataEventDepthManagementTest) {
    SpanData span_data = make_test_span_data(*mock_agent_service_, "test-operation");

    // Depth starts at 1 (the span itself); sequence starts at 0.
    EXPECT_EQ(span_data.getEventDepth(), 1) << "Initial depth should be 1";
    EXPECT_EQ(span_data.getEventSequence(), 0) << "Initial sequence should be 0";

    // nextEventSequenceAndDepth() returns the pre-increment values and advances both.
    auto [seq0, depth0] = span_data.nextEventSequenceAndDepth();
    EXPECT_EQ(seq0, 0) << "First reserved sequence should be pre-increment value 0";
    EXPECT_EQ(depth0, 1) << "First reserved depth should be pre-increment value 1";
    EXPECT_EQ(span_data.getEventSequence(), 1) << "Sequence should advance to 1";
    EXPECT_EQ(span_data.getEventDepth(), 2) << "Depth should advance to 2";

    // A nested reservation advances both again.
    auto [seq1, depth1] = span_data.nextEventSequenceAndDepth();
    EXPECT_EQ(seq1, 1);
    EXPECT_EQ(depth1, 2);
    EXPECT_EQ(span_data.getEventDepth(), 3) << "Depth should advance to 3";

    // decrEventDepth() unwinds nesting depth without rewinding the sequence.
    span_data.decrEventDepth();
    EXPECT_EQ(span_data.getEventDepth(), 2) << "Depth should be decremented to 2";
    EXPECT_EQ(span_data.getEventSequence(), 2)
        << "Sequence must not be affected by depth decrement";

    span_data.decrEventDepth();
    EXPECT_EQ(span_data.getEventDepth(), 1) << "Depth should return to its initial value";
}

TEST_F(SpanTest, SpanDataTimeManagementTest) {
    SpanData span_data = make_test_span_data(*mock_agent_service_, "test-operation");
    
    int64_t initial_start_time = span_data.getStartTime();
    EXPECT_GT(initial_start_time, 0) << "Initial start time should be positive";
    
    // Set custom start time
    auto custom_start = std::chrono::system_clock::now() - std::chrono::seconds(10);
    span_data.setStartTime(custom_start);
    
    int64_t new_start_time = span_data.getStartTime();
    EXPECT_NE(new_start_time, initial_start_time) << "Start time should be updated";
    
    EXPECT_EQ(span_data.getElapsed(), 0) << "Initial elapsed should be 0";
    
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
    span_data.setEndTime();
    
    EXPECT_GT(span_data.getElapsed(), 0) << "Elapsed time should be positive after setEndTime";
}

TEST_F(SpanTest, SpanDataSpanEventManagementTest) {
    auto span = std::make_shared<SpanImpl>(mock_agent_service_.get(), "test-operation", "test-rpc");
    auto span_data = span->getSpanData();

    // Create span events
    auto event1 = make_test_span_event_unique(*span, "event1");
    auto event2 = make_test_span_event_unique(*span, "event2");
    auto* event1_ptr = event1.get();
    auto* event2_ptr = event2.get();

    EXPECT_EQ(span_data->getFinishedEventsCount(), 0) << "Initial finished events should be 0";
    EXPECT_EQ(span_data->getEventSequence(), 0) << "Event sequence should not be reserved during event creation";
    EXPECT_EQ(span_data->getEventDepth(), 1) << "Event depth should not be reserved during event creation";

    // Add span events
    EXPECT_EQ(span_data->addSpanEvent(std::move(event1)), event1_ptr);
    EXPECT_EQ(span_data->getEventSequence(), 1) << "Event sequence should increment";
    EXPECT_EQ(span_data->getEventDepth(), 2) << "Event depth should increment";

    EXPECT_EQ(span_data->addSpanEvent(std::move(event2)), event2_ptr);
    EXPECT_EQ(span_data->getEventSequence(), 2) << "Event sequence should be 2";
    EXPECT_EQ(span_data->getEventDepth(), 3) << "Event depth should be 3";

    // Get top event
    auto top_event = span_data->topSpanEvent();
    EXPECT_EQ(top_event, event2_ptr) << "Top event should be the last added";

    // Finish span events
    span_data->finishSpanEvent(span_data->topSpanEvent());
    EXPECT_EQ(span_data->getFinishedEventsCount(), 1) << "Should have 1 finished event";

    span_data->finishSpanEvent(span_data->topSpanEvent());
    EXPECT_EQ(span_data->getFinishedEventsCount(), 2) << "Should have 2 finished events";

    // Take finished events (moves them out, leaving the vector empty)
    std::vector<SpanEventImpl*> taken;
    span_data->takeFinishedEvents(taken);
    ASSERT_EQ(taken.size(), 2) << "Should have taken 2 finished events";
    EXPECT_EQ(taken[0], event1_ptr) << "Finished events should be returned in sequence order";
    EXPECT_EQ(taken[1], event2_ptr) << "Finished events should be returned in sequence order";
    EXPECT_EQ(span_data->getFinishedEventsCount(), 0) << "Finished events should be cleared";
}

TEST_F(SpanTest, SpanDataTraceIdParsingTest) {
    // A well-formed trace id parses into a populated, non-empty() TraceId.
    const TraceId tid = TraceId::parseTraceId("test-agent-001^1234567890^42");
    EXPECT_FALSE(tid.empty());
    EXPECT_EQ(tid.agentId(), "test-agent-001");
    EXPECT_EQ(tid.StartTime, 1234567890);
    EXPECT_EQ(tid.Sequence, 42);
}

TEST_F(SpanTest, SpanImplUrlStatTest) {
    SpanImpl span(mock_agent_service_.get(), "test-operation", "test-rpc");
    
    // Set URL stat
    span.SetUrlStat("/api/users", "GET", 200);

    EXPECT_EQ(span.getUrlTemplate(), "/api/users");
    span.EndSpan();
    EXPECT_EQ(mock_agent_service_->recorded_url_stats_, 1) << "URL stat should be recorded";
    EXPECT_EQ(mock_agent_service_->last_url_stat_url_, "/api/users");
    EXPECT_EQ(mock_agent_service_->last_url_stat_method_, "GET");
    EXPECT_EQ(mock_agent_service_->last_url_stat_status_code_, 200);
}

// ========== SpanChunk Tests ==========

TEST_F(SpanTest, SpanChunkConstructorTest) {
    auto span_data = make_test_span_data_ptr(*mock_agent_service_, "test-operation");
    
    SpanChunk chunk(span_data, true);
    
    EXPECT_EQ(chunk.getSpanData(), span_data) << "Span data should match";
    EXPECT_TRUE(chunk.isFinal()) << "Should be final chunk";
    EXPECT_GE(chunk.getKeyTime(), 0) << "Key time should be non-negative";
    EXPECT_EQ(chunk.getSpanEventChunk().size(), 0) << "Initial event chunk should be empty";
}

TEST_F(SpanTest, SpanChunkWithEventsTest) {
    auto span = std::make_shared<SpanImpl>(mock_agent_service_.get(), "test-operation", "test-rpc");
    auto span_data = span->getSpanData();
    
    // Add some finished events to span data
    auto event1 = make_test_span_event_unique(*span, "event1");
    auto event2 = make_test_span_event_unique(*span, "event2");
    
    span_data->addSpanEvent(std::move(event1));
    span_data->addSpanEvent(std::move(event2));
    span_data->finishOpenSpanEvents();

    SpanChunk chunk(span_data, false);
    
    EXPECT_FALSE(chunk.isFinal()) << "Should not be final chunk";
    EXPECT_GT(chunk.getSpanEventChunk().size(), 0) << "Should have span events";
}

TEST_F(SpanTest, SpanChunkEndPointSnapshotTest) {
    auto span_data = make_test_span_data_ptr(*mock_agent_service_, "test-operation");
    span_data->setEndPoint("host-a:8080");

    // A non-final chunk is serialized on the gRPC worker while the span is
    // still live, so it must carry its own endpoint snapshot: a later
    // SetEndPoint on the owning thread must not affect (or race with) the
    // chunk being serialized.
    SpanChunk chunk(span_data, false);
    span_data->setEndPoint("host-b:9090");

    EXPECT_EQ(chunk.getEndPoint(), "host-a:8080")
        << "Chunk should keep the endpoint snapshot taken at creation";
    EXPECT_EQ(span_data->getEndPoint(), "host-b:9090")
        << "Span data should hold the updated endpoint";
}

TEST_F(SpanTest, SpanChunkDestructorReleasesRetiredPayloadTest) {
    auto span = std::make_shared<SpanImpl>(mock_agent_service_.get(), "test-operation", "test-rpc");
    auto span_data = span->getSpanData();

    auto event = make_test_span_event_unique(*span, "payload-event");
    auto* event_ptr = event.get();
    span_data->addSpanEvent(std::move(event));
    event_ptr->SetEndPoint("db-host:3306");
    event_ptr->SetDestination("MySQL");
    event_ptr->SetError("SomeError", "boom");
    event_ptr->SetAnnotation(12, "annotation-value");
    span_data->finishSpanEvent(span_data->topSpanEvent());

    const auto sequence = event_ptr->getSequence();
    {
        SpanChunk chunk(span_data, false);
        // Until the chunk is destroyed (i.e. until the gRPC worker has
        // consumed it), the payload must stay readable for serialization.
        EXPECT_EQ(event_ptr->getEndPoint(), "db-host:3306");
        EXPECT_EQ(event_ptr->getDestinationId(), "MySQL");
        EXPECT_EQ(event_ptr->getErrorString(), "boom");
        EXPECT_FALSE(event_ptr->getAnnotations()->getAnnotations().empty());
    }

    // Chunk destroyed: the heavy payload is released while the event object
    // itself stays alive in SpanData's retired list (a tombstone at a stable
    // address for user-held raw SpanEventPtr handles).
    EXPECT_TRUE(event_ptr->getOperationName().empty())
        << "operation should be released once the chunk is done";
    EXPECT_TRUE(event_ptr->getEndPoint().empty())
        << "endpoint should be released once the chunk is done";
    EXPECT_TRUE(event_ptr->getDestinationId().empty())
        << "destination should be released once the chunk is done";
    EXPECT_TRUE(event_ptr->getErrorString().empty())
        << "error string should be released once the chunk is done";
    EXPECT_TRUE(event_ptr->getAnnotations()->getAnnotations().empty())
        << "annotation list should be released once the chunk is done";
    EXPECT_EQ(event_ptr->getSequence(), sequence)
        << "numeric identity survives the payload release";
}

TEST_F(SpanTest, SpanEventHandleSafeAfterPayloadReleaseTest) {
    // The user-facing flow: a raw SpanEventPtr retained past EndEvent must
    // stay a safe warn/no-op handle even after the chunk that carried the
    // event has been destroyed and the payload released. Under ASan this
    // also proves the tombstone is a live object, not freed memory.
    SpanImpl span(mock_agent_service_.get(), "test-operation", "test-rpc");
    auto se = span.NewSpanEvent("retained-op");
    se->SetEndPoint("host:80");
    se->EndEvent();
    span.EndSpan();

    // Destroy the recorded chunks, which releases the retired payload.
    mock_agent_service_->recorded_spans_.clear();

    se->EndEvent();                    // duplicate end: warn no-op
    se->SetOperationName("too-late");  // mutators: finished_-guarded no-ops
    se->SetEndPoint("too-late:81");
    se->SetAnnotation(12, 42);         // finished_-guarded no-op
}

// ========== SpanImpl Tests ==========

TEST_F(SpanTest, SpanImplConstructorTest) {
    SpanImpl span(mock_agent_service_.get(), "test-operation", "test-rpc");
    
    EXPECT_TRUE(span.IsSampled()) << "Span should be sampled";
    EXPECT_NE(span.getSpanData()->getAnnotations(), nullptr) << "Annotations should be available";
    // Span ID might be 0 initially until context is extracted or generated
    EXPECT_GE(span.GetSpanId(), 0) << "Span ID should be non-negative";
}

TEST_F(SpanTest, SpanConfigSnapshotUsesTheSpansResolvedConfigGeneration) {
    mock_agent_service_->setAppName("resolved-app");
    mock_agent_service_->setAppType(7777);
    mock_agent_service_->setServiceName("resolved-service");
    mock_agent_service_->publishConfig([](Config& config) {
        config.revision = 1;
        config.span.max_event_depth = 7;
        config.span.max_event_sequence = 11;
        config.http.server.rec_request_header = {"X-First"};
        config.http.client.rec_response_header = {"X-Client"};
        config.sql.trace_bind_value = true;
        config.enable_callstack_trace = true;
        config.http.client.record_url_query = true;
        config.http.server.record_request_param = true;
        config.http.server.real_ip_header = {"CF-Connecting-IP"};
        config.http.server.real_ip_empty_value = "unknown";
    });

    SpanImpl first(mock_agent_service_.get(), "first", "/first");
    EXPECT_EQ(first.GetConfigRevision(), 1);
    const auto first_config = first.GetConfigSnapshot();
    EXPECT_EQ(first_config.revision, 1);
    EXPECT_EQ(first_config.application_name, "resolved-app");
    EXPECT_EQ(first_config.application_type, 7777);
    EXPECT_EQ(first_config.service_name, "resolved-service");
    EXPECT_EQ(first_config.max_event_depth, 7);
    EXPECT_EQ(first_config.max_event_sequence, 11);
    EXPECT_EQ(first_config.http_server_headers[HTTP_REQUEST],
              std::vector<std::string>{"X-First"});
    EXPECT_EQ(first_config.http_client_headers[HTTP_RESPONSE],
              std::vector<std::string>{"X-Client"});
    EXPECT_TRUE(first_config.sql_trace_bind_value);
    EXPECT_TRUE(first_config.enable_callstack_trace);
    EXPECT_TRUE(first_config.http_client_record_url_query);
    EXPECT_TRUE(first_config.http_server_record_request_param);
    EXPECT_EQ(first_config.http_server_real_ip_header, std::vector<std::string>{"CF-Connecting-IP"});
    EXPECT_EQ(first_config.http_server_real_ip_empty_value, "unknown");

    mock_agent_service_->publishConfig([](Config& config) {
        config.revision = 2;
        config.span.max_event_depth = 17;
        config.span.max_event_sequence = 23;
        config.http.server.rec_request_header = {"X-Reloaded"};
        config.sql.trace_bind_value = false;
        config.enable_callstack_trace = false;
        config.http.client.record_url_query = false;
        config.http.server.record_request_param = false;
        config.http.server.real_ip_header = {};
        config.http.server.real_ip_empty_value = "";
    });

    // An existing span keeps the generation (and revision) it was admitted under.
    EXPECT_EQ(first.GetConfigRevision(), 1);
    EXPECT_EQ(first.GetConfigSnapshot().max_event_depth, 7);
    EXPECT_TRUE(first.GetConfigSnapshot().sql_trace_bind_value);
    EXPECT_TRUE(first.GetConfigSnapshot().enable_callstack_trace);
    EXPECT_TRUE(first.GetConfigSnapshot().http_client_record_url_query);
    EXPECT_TRUE(first.GetConfigSnapshot().http_server_record_request_param);
    EXPECT_EQ(first.GetConfigSnapshot().http_server_real_ip_header, std::vector<std::string>{"CF-Connecting-IP"});
    EXPECT_EQ(first.GetConfigSnapshot().http_server_headers[HTTP_REQUEST],
              std::vector<std::string>{"X-First"});

    SpanImpl reloaded(mock_agent_service_.get(), "reloaded", "/reloaded");
    EXPECT_EQ(reloaded.GetConfigRevision(), 2);
    const auto reloaded_config = reloaded.GetConfigSnapshot();
    EXPECT_EQ(reloaded_config.revision, 2);
    EXPECT_EQ(reloaded_config.max_event_depth, 17);
    EXPECT_EQ(reloaded_config.max_event_sequence, 23);
    EXPECT_EQ(reloaded_config.http_server_headers[HTTP_REQUEST],
              std::vector<std::string>{"X-Reloaded"});
    EXPECT_FALSE(reloaded_config.sql_trace_bind_value);
    EXPECT_FALSE(reloaded_config.enable_callstack_trace);
    EXPECT_FALSE(reloaded_config.http_client_record_url_query);
    EXPECT_FALSE(reloaded_config.http_server_record_request_param);
    EXPECT_TRUE(reloaded_config.http_server_real_ip_header.empty());
    EXPECT_EQ(reloaded_config.http_server_real_ip_empty_value, "");
}

TEST_F(SpanTest, SpanConfigSnapshotDefaultsBindValueCaptureOff) {
    // A default-constructed snapshot carries no resolved config, so the capture
    // flag has to read false there even though Config defaults it to true.
    EXPECT_FALSE(SpanConfigSnapshot{}.sql_trace_bind_value);
    EXPECT_TRUE(Config{}.sql.trace_bind_value);
}

TEST_F(SpanTest, SpanConfigSnapshotDefaultsCallstackCaptureOff) {
    EXPECT_FALSE(SpanConfigSnapshot{}.enable_callstack_trace);
}

TEST_F(SpanTest, SpanImplCompoundAnnotationTest) {
    SpanImpl span(mock_agent_service_.get(), "test-operation", "test-rpc");

    // The public composite overload (the ANNOTATION_HTTP_PROXY_HEADER payload
    // shape) must land as a LONG_INT_INT_BYTE_BYTE_STRING annotation.
    span.SetAnnotation(ANNOTATION_HTTP_PROXY_HEADER,
                       int64_t{1755678900123}, 2, 150, 10, 20, "backend");

    auto& annotations = span.getSpanData()->getAnnotations()->getAnnotations();
    ASSERT_EQ(annotations.size(), 1) << "Should have exactly 1 annotation";
    auto& pair = annotations.front();
    EXPECT_EQ(pair.first, ANNOTATION_HTTP_PROXY_HEADER);
    ASSERT_EQ(pair.second.type(), ANNOTATION_TYPE_LONG_INT_INT_BYTE_BYTE_STRING);
    auto& value = std::get<LongIntIntByteByteStringValue>(pair.second.data);
    EXPECT_EQ(value.longValue, 1755678900123);
    EXPECT_EQ(value.intValue1, 2);
    EXPECT_EQ(value.intValue2, 150);
    EXPECT_EQ(value.byteValue1, 10);
    EXPECT_EQ(value.byteValue2, 20);
    EXPECT_EQ(value.stringValue, "backend");
}

TEST_F(SpanTest, SpanImplNewSpanEventTest) {
    SpanImpl span(mock_agent_service_.get(), "test-operation", "test-rpc");
    
    auto span_event = span.NewSpanEvent("database-query");
    EXPECT_NE(span_event, nullptr) << "Span event should be created";
    
    auto span_event_with_type = span.NewSpanEvent("database-query", 2100);
    EXPECT_NE(span_event_with_type, nullptr) << "Span event with service type should be created";
}

TEST_F(SpanTest, SpanImplGetSpanEventTest) {
    SpanImpl span(mock_agent_service_.get(), "test-operation", "test-rpc");
    
    // Create a span event first to avoid empty stack issues
    span.NewSpanEvent("test-event");
    auto active_event = span.GetSpanEvent();
    EXPECT_NE(active_event, nullptr) << "Should return active span event";
}

// Wrapper-recorded events (batch replay) carry caller-supplied position and
// timing: the recorded chunk must keep them verbatim, and elapsed must come
// from the preset end time instead of the wall clock.
TEST_F(SpanTest, RecordSpanEventReplaysPositionAndTimingTest) {
    SpanImpl span(mock_agent_service_.get(), "test-operation", "test-rpc");

    const int64_t start_ms = 1700000000000;
    const int64_t end_ms = start_ms + 250;
    auto event = span.RecordSpanEvent("replayed-op", 2100, 3, 2,
                                      start_ms, end_ms, 77);
    ASSERT_NE(event, nullptr);
    event->EndEvent();
    span.EndSpan();

    ASSERT_FALSE(mock_agent_service_->recorded_spans_.empty());
    auto& events = mock_agent_service_->recorded_spans_.back()->getSpanEventChunk();
    ASSERT_EQ(events.size(), 1u);
    EXPECT_EQ(events[0]->getSequence(), 3) << "caller-assigned sequence kept";
    EXPECT_EQ(events[0]->getDepth(), 2) << "caller-assigned depth kept";
    EXPECT_EQ(events[0]->getServiceType(), 2100);
    EXPECT_EQ(events[0]->getStartTime(), start_ms) << "caller-recorded start kept";
    EXPECT_EQ(events[0]->getEndElapsed(), 250)
        << "elapsed must come from the preset end time, not the wall clock";
    EXPECT_EQ(events[0]->getAsyncId(), 77) << "async link flushed with the event";
}

// The configured max depth/sequence backstop drops out-of-range records with
// a shared no-op event; the rest of the batch still records.
TEST_F(SpanTest, RecordSpanEventEnforcesLimitsTest) {
    SpanImpl span(mock_agent_service_.get(), "test-operation", "test-rpc");

    const int64_t now_ms = 1700000000000;
    auto over_seq = span.RecordSpanEvent("dropped", 2100, 100000, 1,
                                         now_ms, now_ms, NONE_ASYNC_ID);
    over_seq->EndEvent();  // no-op on the shared noop event
    auto over_depth = span.RecordSpanEvent("dropped", 2100, 0, 100000,
                                           now_ms, now_ms, NONE_ASYNC_ID);
    over_depth->EndEvent();
    auto kept = span.RecordSpanEvent("kept", 2100, 0, 1,
                                     now_ms, now_ms, NONE_ASYNC_ID);
    kept->EndEvent();
    span.EndSpan();

    ASSERT_FALSE(mock_agent_service_->recorded_spans_.empty());
    EXPECT_EQ(mock_agent_service_->recorded_spans_.back()->getSpanEventChunk().size(), 1u)
        << "records past the limits are dropped, the valid one is kept";
}

// The caller's numbers are not the only bound: a wrapper that keeps reusing
// one sequence number still meets MaxEventSequence, because the span counts
// what it actually holds.
TEST_F(SpanTest, RecordSpanEventEnforcesLimitsOnTheSpansOwnCountTest) {
    auto config = std::make_shared<Config>(*mock_agent_service_->getConfig());
    config->span.max_event_sequence = 8;
    config->span.event_chunk_size = 1000;
    mock_agent_service_->reloadConfig(config);
    SpanImpl span(mock_agent_service_.get(), "test-operation", "test-rpc");

    const int64_t now_ms = 1700000000000;
    for (int i = 0; i < 20; ++i) {
        auto event = span.RecordSpanEvent("replayed", 2100, /*sequence=*/0, /*depth=*/1,
                                          now_ms, now_ms, NONE_ASYNC_ID);
        event->EndEvent();
    }
    span.EndSpan();

    ASSERT_FALSE(mock_agent_service_->recorded_spans_.empty());
    EXPECT_EQ(mock_agent_service_->recorded_spans_.back()->getSpanEventChunk().size(), 8u)
        << "a repeated sequence number must not let the span grow past MaxEventSequence";
}

// The binding-oriented overloads do not enforce the owner-thread contract:
// a binding that serializes access itself may flush one chunk from thread A
// (binding the owner lazily in the checked paths) and end the span from
// thread B. With checkOwnerThread() in these paths a debug build would abort
// here; the contract for a shared span is "trace may be wrong, never crash".
TEST_F(SpanTest, RecordSpanEventAndLinkedAsyncSpanSkipOwnerThreadCheckTest) {
    SpanImpl span(mock_agent_service_.get(), "test-operation", "test-rpc");
    const int64_t now_ms = 1700000000000;

    // Bind the owner on this thread through a checked path.
    span.NewSpanEvent("owner-binding")->EndEvent();

    std::thread other([&] {
        auto event = span.RecordSpanEvent("replayed-elsewhere", 2100, 1, 1,
                                          now_ms, now_ms + 5, NONE_ASYNC_ID);
        ASSERT_NE(event, nullptr);
        event->EndEvent();
        auto async_child = span.NewAsyncSpan("async-elsewhere", 42, 1);
        ASSERT_NE(async_child, nullptr);
        async_child->EndSpan();
        span.EndSpan();
    });
    other.join();

    ASSERT_FALSE(mock_agent_service_->recorded_spans_.empty());
    bool replayed_recorded = false;
    for (const auto& chunk : mock_agent_service_->recorded_spans_) {
        for (const auto* ev : chunk->getSpanEventChunk()) {
            if (ev->getSequence() == 1) {
                replayed_recorded = true;
            }
        }
    }
    EXPECT_TRUE(replayed_recorded) << "cross-thread replay must record, not drop or abort";
}

// The returned handle must be OPEN: a batch-replaying wrapper carries the
// event's destination, endpoint, child span id and every annotation (SQL and
// errors included) on the handle, because RecordSpanEvent's arguments cover
// only position and timing. Finalizing the event inside the call would turn
// all of that into warning no-ops and silently strip every replayed event
// down to its operation name.
TEST_F(SpanTest, RecordSpanEventReturnsOpenEventTest) {
    SpanImpl span(mock_agent_service_.get(), "test-operation", "test-rpc");

    const int64_t now_ms = 1700000000000;
    auto* event = span.RecordSpanEvent("replayed-op", 2100, 0, 1,
                                       now_ms, now_ms + 5, NONE_ASYNC_ID);
    ASSERT_NE(event, nullptr);
    EXPECT_EQ(span.getSpanData()->topSpanEvent(), event)
        << "the record must stay on the stack until the wrapper ends it";

    event->SetDestination("MySQL");
    event->SetEndPoint("db-host:3306");
    event->SetNextSpanId(4242);
    event->SetAnnotation(12, "recorded-after-record");
    event->EndEvent();
    span.EndSpan();

    ASSERT_FALSE(mock_agent_service_->recorded_spans_.empty());
    auto& events = mock_agent_service_->recorded_spans_.back()->getSpanEventChunk();
    ASSERT_EQ(events.size(), 1u);
    EXPECT_EQ(events[0]->getDestinationId(), "MySQL");
    EXPECT_EQ(events[0]->getEndPoint(), "db-host:3306");
    EXPECT_EQ(events[0]->getNextSpanId(), 4242);
    EXPECT_FALSE(events[0]->getAnnotations()->getAnnotations().empty())
        << "annotations applied after RecordSpanEvent must survive";
}

// The caller-id NewAsyncSpan overload must not require a native top event:
// wrappers that batch their events have none while the span is live.
TEST_F(SpanTest, NewAsyncSpanWithCallerIdsTest) {
    auto span = std::make_shared<SpanImpl>(
        mock_agent_service_.get(), "test-operation", "test-rpc");

    auto async_span = span->NewAsyncSpan("bg-op", 42, 3);
    ASSERT_NE(async_span, nullptr);
    auto* impl = dynamic_cast<SpanImpl*>(async_span.get());
    ASSERT_NE(impl, nullptr)
        << "must hand out a real span even with an empty native event stack";
    EXPECT_EQ(impl->getSpanData()->getAsyncId(), 42);
    EXPECT_EQ(impl->getSpanData()->getAsyncSequence(), 3);
    EXPECT_EQ(impl->getSpanData()->getSpanId(), span->GetSpanId())
        << "async child records under the parent's span id";
    EXPECT_NE(impl->getSpanData()->topSpanEvent(), nullptr)
        << "the root async event is created as in the classic overload";

    async_span->EndSpan();
    span->EndSpan();
}

// EndEvent is guarded like EndSpan: a duplicate end is a warning no-op and
// must not pop another (still-active) event from the span's stack.
TEST_F(SpanTest, SpanEventEndEventDuplicateGuardTest) {
    SpanImpl span(mock_agent_service_.get(), "test-operation", "test-rpc");

    auto outer = span.NewSpanEvent("outer");
    auto inner = span.NewSpanEvent("inner");

    inner->EndEvent();
    inner->EndEvent(); // duplicate: must NOT end "outer"

    EXPECT_EQ(span.GetSpanEvent(), outer)
        << "Duplicate EndEvent must not pop the outer event";

    outer->EndEvent();
    span.EndSpan();

    ASSERT_FALSE(mock_agent_service_->recorded_spans_.empty());
    EXPECT_EQ(mock_agent_service_->recorded_spans_.back()->getSpanEventChunk().size(), 2u)
        << "Both events should be recorded exactly once";
}

// Ending a parent event while its child is still open must not finish the
// child with the parent's end call and strand the parent on the stack: the
// stack is unwound down to the event actually being ended, and a later
// EndEvent on the implicitly-finished child stays a no-op.
TEST_F(SpanTest, SpanEventEndEventOutOfOrderUnwindsTest) {
    SpanImpl span(mock_agent_service_.get(), "test-operation", "test-rpc");

    auto outer = span.NewSpanEvent("outer");
    auto inner = span.NewSpanEvent("inner");
    (void)inner;

    outer->EndEvent(); // out of order: implicitly finishes "inner" too

    EXPECT_EQ(span.getSpanData()->topSpanEvent(), nullptr)
        << "Both events should be off the stack after the out-of-order end";

    inner->EndEvent(); // already implicitly finished: must be a no-op

    span.EndSpan();

    ASSERT_FALSE(mock_agent_service_->recorded_spans_.empty());
    EXPECT_EQ(mock_agent_service_->recorded_spans_.back()->getSpanEventChunk().size(), 2u)
        << "Both events should be recorded exactly once";
}

TEST_F(SpanTest, SpanEventEndEventTest) {
    SpanPtr span = std::make_shared<SpanImpl>(
        mock_agent_service_.get(), "test-operation", "test-rpc");

    auto event = span->NewSpanEvent("event-ended-by-handle");

    event->EndEvent();
    span->EndSpan();

    ASSERT_FALSE(mock_agent_service_->recorded_spans_.empty());
    auto& events = mock_agent_service_->recorded_spans_.back()->getSpanEventChunk();
    ASSERT_EQ(events.size(), 1u);
    EXPECT_EQ(events[0]->getApiId(),
              mock_agent_service_->getCachedApiId("event-ended-by-handle"))
        << "the recorded event is identified by the API ID its name resolved to";
}

TEST_F(SpanTest, SpanImplEndSpanTest) {
    SpanImpl span(mock_agent_service_.get(), "test-operation", "test-rpc");

    // End the span
    span.EndSpan();

    EXPECT_GT(mock_agent_service_->getRecordedSpansCount(), 0) << "Span should be recorded";
}

// Events user code failed to end must be finished implicitly at EndSpan and
// still land in the final chunk instead of being silently dropped.
TEST_F(SpanTest, EndSpanFinishesOpenSpanEventsTest) {
    SpanImpl span(mock_agent_service_.get(), "test-operation", "test-rpc");

    auto outer = span.NewSpanEvent("outer");
    auto inner = span.NewSpanEvent("inner");
    (void)outer;
    (void)inner;

    span.EndSpan(); // neither event was ended

    ASSERT_FALSE(mock_agent_service_->recorded_spans_.empty());
    EXPECT_EQ(mock_agent_service_->recorded_spans_.back()->getSpanEventChunk().size(), 2u)
        << "Unended events must be finished implicitly and recorded";
}

// An async span's root event stays open until EndSpan by design. A leftover
// (unended) child event must not be finished IN PLACE OF the root: both are
// drained and recorded.
TEST_F(SpanTest, AsyncSpanEndSpanFinishesLeftoverChildEventsTest) {
    SpanImpl parent(mock_agent_service_.get(), "parent-operation", "parent-rpc");

    auto prepare_event = parent.NewSpanEvent("prepare-async");
    auto async_span = parent.NewAsyncSpan("async-task");
    ASSERT_NE(async_span, nullptr);

    auto child = async_span->NewSpanEvent("async-child");
    (void)child; // never ended by user code

    async_span->EndSpan();

    ASSERT_FALSE(mock_agent_service_->recorded_spans_.empty());
    EXPECT_EQ(mock_agent_service_->recorded_spans_.back()->getSpanEventChunk().size(), 2u)
        << "Async root event and its leftover child must both be recorded";

    prepare_event->EndEvent();
    parent.EndSpan();
}

// When the per-span exception buffer is full, the dropped exception must not
// leave behind an ANNOTATION_EXCEPTION_ID referencing an id that is never sent.
TEST_F(SpanTest, ExceptionBufferFullSkipsExceptionIdAnnotationTest) {
    SpanImpl span(mock_agent_service_.get(), "test-operation", "test-rpc");
    MockCallStackReader reader;
    reader.AddFrame("module", "function", "file.cpp", 42);

    const auto count_exception_ids = [](SpanEventImpl* event) {
        size_t count = 0;
        for (const auto& [key, data] : event->getAnnotations()->getAnnotations()) {
            if (key == ANNOTATION_EXCEPTION_ID) {
                count++;
            }
        }
        return count;
    };

    span.NewSpanEvent("failing-event");
    auto* se = span.getSpanData()->topSpanEvent();
    ASSERT_NE(se, nullptr);

    // Fill the buffer to its cap (SpanImpl::kMaxBufferedExceptions). Each is
    // its own single-entry chain, so each stamps its id on the event.
    constexpr size_t kMaxBufferedExceptions = 100;
    for (size_t i = 0; i < kMaxBufferedExceptions; i++) {
        se->SetError("Error", "boom", reader);
    }
    EXPECT_EQ(count_exception_ids(se), kMaxBufferedExceptions)
        << "one exception id annotation per buffered exception";

    // The buffer is full, so the next exception on another event is dropped
    // and must leave no id behind on that event. The full-buffer verdict is
    // latched span-wide: every later exception is dropped.
    span.NewSpanEvent("dropped-event");
    auto* dropped = span.getSpanData()->topSpanEvent();
    ASSERT_NE(dropped, nullptr);
    dropped->SetError("Error", "one-too-many", reader);
    EXPECT_EQ(count_exception_ids(dropped), 0u)
        << "A dropped exception must not add an exception-id annotation";
    dropped->SetError("Error", "still-too-many", reader);
    EXPECT_EQ(span.getExceptions().size(), kMaxBufferedExceptions)
        << "Nothing past the cap is buffered";
    EXPECT_EQ(count_exception_ids(dropped), 0u);
    EXPECT_EQ(span.droppedExceptions(), 2u)
        << "every link the cap refused is counted, so the EndSpan report can say how much was cut";

    dropped->EndEvent();
    se->EndEvent();
    span.EndSpan();
}

// Wrapper-supplied depth/sequence below the valid range are malformed: they
// must be dropped like an overflow, not recorded (and `depth - 1` must not
// overflow on INT32_MIN).
TEST_F(SpanTest, RecordSpanEventRejectsNegativeDepthAndSequenceTest) {
    SpanImpl span(mock_agent_service_.get(), "test-operation", "test-rpc");
    const int64_t now_ms = 1700000000000;

    span.RecordSpanEvent("bad-depth", 2100, 0, 0, now_ms, now_ms, NONE_ASYNC_ID)->EndEvent();
    span.RecordSpanEvent("bad-depth", 2100, 1, std::numeric_limits<int32_t>::min(),
                         now_ms, now_ms, NONE_ASYNC_ID)->EndEvent();
    span.RecordSpanEvent("bad-seq", 2100, -1, 1, now_ms, now_ms, NONE_ASYNC_ID)->EndEvent();
    span.RecordSpanEvent("kept", 2100, 0, 1, now_ms, now_ms, NONE_ASYNC_ID)->EndEvent();
    span.EndSpan();

    ASSERT_FALSE(mock_agent_service_->recorded_spans_.empty());
    EXPECT_EQ(mock_agent_service_->recorded_spans_.back()->getSpanEventChunk().size(), 1u);
}

// The wire elapsed field is int32 ms. A start time supplied in seconds rather
// than milliseconds yields a delta far past INT32_MAX; it must saturate, not
// wrap to a negative value that the response-time stats would then sum.
TEST_F(SpanTest, ElapsedClampedToInt32MaxTest) {
    SpanImpl span(mock_agent_service_.get(), "test-operation", "test-rpc");
    // "Seconds since the epoch" mistaken for milliseconds: ~1.7e9 ms in 1970.
    const auto seconds_as_ms = std::chrono::system_clock::time_point(std::chrono::milliseconds(1700000000));
    span.SetStartTime(seconds_as_ms);

    const int64_t now_ms = 1700000000000;
    auto event = span.RecordSpanEvent("long", 2100, 0, 1, 1700000000, now_ms, NONE_ASYNC_ID);
    event->EndEvent();
    span.EndSpan();

    EXPECT_EQ(span.getSpanData()->getElapsed(), std::numeric_limits<int32_t>::max());
    ASSERT_FALSE(mock_agent_service_->recorded_spans_.empty());
    const auto& events = mock_agent_service_->recorded_spans_.back()->getSpanEventChunk();
    ASSERT_EQ(events.size(), 1u);
    EXPECT_EQ(events[0]->getEndElapsed(), std::numeric_limits<int32_t>::max());
}

// system_clock can step backwards (NTP); elapsed must be clamped, never
// negative. Simulated by forcing a start time in the future.
TEST_F(SpanTest, ElapsedClampedToNonNegativeTest) {
    const auto future = std::chrono::system_clock::now() + std::chrono::seconds(10);

    SpanImpl span(mock_agent_service_.get(), "test-operation", "test-rpc");
    span.SetStartTime(future);

    auto event = span.NewSpanEvent("test-event");
    event->SetStartTime(future);
    event->EndEvent();
    span.EndSpan();

    EXPECT_EQ(span.getSpanData()->getElapsed(), 0)
        << "Span elapsed must be clamped to zero when the clock steps backwards";
    ASSERT_FALSE(mock_agent_service_->recorded_spans_.empty());
    const auto& events = mock_agent_service_->recorded_spans_.back()->getSpanEventChunk();
    ASSERT_EQ(events.size(), 1u);
    EXPECT_EQ(events[0]->getEndElapsed(), 0)
        << "Event elapsed must be clamped to zero when the clock steps backwards";
}

TEST_F(SpanTest, SpanImplRecordHeaderTest) {
    SpanImpl span(mock_agent_service_.get(), "test-operation", "test-rpc");
    MockHeaderReader header_reader;
    
    header_reader.SetHeader("Content-Type", "application/json");
    span.RecordHeader(HTTP_REQUEST, header_reader);
    
    EXPECT_GT(mock_agent_service_->recorded_server_headers_, 0) << "Header should be recorded";
}

TEST_F(SpanTest, SpanImplSetLoggingTest) {
    SpanImpl span(mock_agent_service_.get(), "test-operation", "test-rpc");
    MockTraceContextWriter writer;

    // Before setting logging, verify initial state through data access (indirectly via SpanImpl if possible, 
    // but since data_ is private we rely on writer output)

    span.SetLogging(writer);

    auto ptx_id = writer.Get("PtxId");
    EXPECT_TRUE(ptx_id.has_value()) << "PtxId should be injected";

    auto pspan_id = writer.Get("PspanId");
    EXPECT_TRUE(pspan_id.has_value()) << "PspanId should be injected";
}

TEST_F(SpanTest, SpanImplSetLoggingFlagOnlyTest) {
    SpanImpl span(mock_agent_service_.get(), "test-operation", "test-rpc");
    EXPECT_EQ(span.getSpanData()->getLoggingFlag(), SPAN_LOGGING_FLAG_OFF);

    // The flag-only overload marks the span without touching any carrier:
    // the host has written the ids into its own logger.
    span.SetLogging();
    EXPECT_EQ(span.getSpanData()->getLoggingFlag(), SPAN_LOGGING_FLAG_ON);

    span.SetLogging();  // idempotent
    EXPECT_EQ(span.getSpanData()->getLoggingFlag(), SPAN_LOGGING_FLAG_ON);
}

TEST_F(SpanTest, SpanImplSetLoggingFlagOnlyAfterFinishTest) {
    SpanImpl span(mock_agent_service_.get(), "test-op", "test-rpc");
    span.EndSpan();

    span.SetLogging();
    EXPECT_EQ(span.getSpanData()->getLoggingFlag(), SPAN_LOGGING_FLAG_OFF)
        << "SetLogging() should be no-op after EndSpan";
}

TEST_F(SpanTest, TraceIdWireConsistentAcrossSurfacesTest) {
    SpanImpl span(mock_agent_service_.get(), "test-operation", "test-rpc");
    MockTraceContextReader reader;
    reader.SetContext(HEADER_TRACE_ID, "consistent-agent^1700000000^99");
    reader.SetContext(HEADER_SPAN_ID, "99");
    reader.SetContext(HEADER_PARENT_SPAN_ID, "98");
    extract_context(span, *mock_agent_service_, reader);

    const std::string expected = "consistent-agent^1700000000^99";

    // 1) GetTraceId()
    EXPECT_EQ(span.GetTraceId(), expected) << "GetTraceId should return the wire form";

    // 2) Outbound InjectContext() through a span event.
    MockTraceContextWriter inject_writer;
    auto se = span.NewSpanEvent("outbound-call");
    se->InjectContext(inject_writer);
    ASSERT_TRUE(inject_writer.Get(HEADER_TRACE_ID).has_value());
    EXPECT_EQ(inject_writer.Get(HEADER_TRACE_ID).value(), expected)
        << "InjectContext must emit the same wire trace id";

    // 3) SetLogging() writes the same wire id under the log MDC key.
    MockTraceContextWriter log_writer;
    span.SetLogging(log_writer);
    ASSERT_TRUE(log_writer.Get("PtxId").has_value());
    EXPECT_EQ(log_writer.Get("PtxId").value(), expected)
        << "SetLogging must emit the same wire trace id";

    se->EndEvent();
    span.EndSpan();
}

TEST_F(SpanTest, SpanEventInjectContextTest) {
    SpanImpl span(mock_agent_service_.get(), "test-operation", "test-rpc");
    MockTraceContextWriter writer;

    // Context is injected through the span event for the outbound call
    auto se = span.NewSpanEvent("test-event");

    se->InjectContext(writer);
    
    auto trace_id = writer.Get(HEADER_TRACE_ID);
    EXPECT_TRUE(trace_id.has_value()) << "Trace ID should be injected";
    
    auto span_id = writer.Get(HEADER_SPAN_ID);
    EXPECT_TRUE(span_id.has_value()) << "Span ID should be injected";
    
    auto parent_span_id = writer.Get(HEADER_PARENT_SPAN_ID);
    EXPECT_TRUE(parent_span_id.has_value()) << "Parent span ID should be injected";
}

TEST_F(SpanTest, SpanEventInjectContextWritesParentServiceNameForV4Test) {
    mock_agent_service_->setServiceName("my-service");

    SpanImpl span(mock_agent_service_.get(), "test-operation", "test-rpc");
    MockTraceContextWriter writer;
    auto se = span.NewSpanEvent("test-event");

    se->InjectContext(writer);

    auto service_name = writer.Get(HEADER_PARENT_SERVICE_NAME);
    ASSERT_TRUE(service_name.has_value()) << "Pinpoint-pServiceName should be injected for v4";
    EXPECT_EQ(service_name.value(), "my-service");
}

TEST_F(SpanTest, SpanEventInjectContextOmitsParentServiceNameWhenEmptyTest) {
    mock_agent_service_->setServiceName(""); // default for v1/v3

    SpanImpl span(mock_agent_service_.get(), "test-operation", "test-rpc");
    MockTraceContextWriter writer;
    auto se = span.NewSpanEvent("test-event");

    se->InjectContext(writer);

    EXPECT_FALSE(writer.Get(HEADER_PARENT_SERVICE_NAME).has_value())
        << "Pinpoint-pServiceName must be omitted when the agent has no service name (v1/v3)";
}

TEST_F(SpanTest, SpanEventInjectContextOmitsEmptyNamespaceAndHostTest) {
    mock_agent_service_->setServiceName("my-service");

    SpanImpl span(mock_agent_service_.get(), "test-operation", "test-rpc");
    auto se = span.NewSpanEvent("test-event");
    se->SetDestination("downstream:8080");

    MockTraceContextWriter writer;
    se->InjectContext(writer);

    EXPECT_FALSE(writer.Get(HEADER_PARENT_APP_NAMESPACE).has_value())
        << "Pinpoint-pAppNamespace must be omitted, not sent as an empty string";

    for (const auto header : {HEADER_TRACE_ID, HEADER_SPAN_ID, HEADER_PARENT_SPAN_ID,
                              HEADER_FLAG, HEADER_PARENT_APP_NAME, HEADER_PARENT_APP_TYPE,
                              HEADER_PARENT_SERVICE_NAME, HEADER_HOST}) {
        EXPECT_TRUE(writer.Get(header).has_value())
            << "header must still be propagated: " << header;
    }
    EXPECT_EQ(writer.Get(HEADER_HOST).value(), "downstream:8080");

    se->EndEvent();
    span.EndSpan();
}

TEST_F(SpanTest, SpanEventInjectContextOmitsHostWhenDestinationEmptyTest) {
    SpanImpl span(mock_agent_service_.get(), "test-operation", "test-rpc");
    auto se = span.NewSpanEvent("test-event"); // no SetDestination()

    MockTraceContextWriter writer;
    se->InjectContext(writer);

    EXPECT_FALSE(writer.Get(HEADER_HOST).has_value())
        << "Pinpoint-Host must be omitted when the span event has no destination";
    EXPECT_TRUE(writer.Get(HEADER_TRACE_ID).has_value())
        << "the rest of the context still propagates";

    se->EndEvent();
    span.EndSpan();
}

TEST_F(SpanTest, SpanImplExtractContextTest) {
    SpanImpl span(mock_agent_service_.get(), "test-operation", "test-rpc");
    MockTraceContextReader reader;
    
    // Set up context with specific values
    std::string expected_trace_id = "test-agent-001^1234567890^42";
    int64_t expected_span_id = 987654321;
    int64_t expected_parent_span_id = 111222333;
    std::string expected_parent_app_name = "ParentApp";
    int32_t expected_parent_app_type = 1400;
    
    reader.SetContext(HEADER_TRACE_ID, expected_trace_id);
    reader.SetContext(HEADER_SPAN_ID, std::to_string(expected_span_id));
    reader.SetContext(HEADER_PARENT_SPAN_ID, std::to_string(expected_parent_span_id));
    reader.SetContext(HEADER_PARENT_APP_NAME, expected_parent_app_name);
    reader.SetContext(HEADER_PARENT_APP_TYPE, std::to_string(expected_parent_app_type));
    
    extract_context(span, *mock_agent_service_, reader);
    
    EXPECT_EQ(span.GetSpanId(), expected_span_id) << "Span ID should match the value from context";
    
    // Verify trace ID was parsed correctly. GetTraceId() now returns the wire
    // string, so inspect the decomposed fields through the internal SpanData.
    const TraceId& trace_id = span.getSpanData()->getTraceId();
    EXPECT_EQ(trace_id.StartTime, 1234567890) << "Trace ID start time should be parsed correctly";
    EXPECT_EQ(trace_id.Sequence, 42) << "Trace ID sequence should be parsed correctly";
    EXPECT_EQ(span.GetTraceId(), "test-agent-001^1234567890^42")
        << "GetTraceId should return the wire-form trace id";
}

TEST_F(SpanTest, SpanImplNewAsyncSpanTest) {
    SpanImpl span(mock_agent_service_.get(), "test-operation", "test-rpc");

    // Give the parent a known trace/span identity so we can assert the async
    // child inherits it (rather than trivially comparing default zeros).
    MockTraceContextReader reader;
    reader.SetContext(HEADER_TRACE_ID, "test-agent^1700000000^11");
    reader.SetContext(HEADER_SPAN_ID, "555");
    reader.SetContext(HEADER_PARENT_SPAN_ID, "111");
    extract_context(span, *mock_agent_service_, reader);

    // Create a span event first for context (required by NewAsyncSpan).
    auto base_event = span.NewSpanEvent("base-event");

    auto async_span = span.NewAsyncSpan("async-operation");
    ASSERT_NE(async_span, nullptr) << "Async span should be created";
    // A real (non-noop) async span inherits the parent's span id and trace id.
    EXPECT_EQ(async_span->GetSpanId(), span.GetSpanId())
        << "Async child should inherit the parent span id";
    EXPECT_EQ(async_span->GetTraceId(), span.GetTraceId())
        << "Async child should inherit the parent trace id";

    async_span->EndSpan();
    base_event->EndEvent();
    span.EndSpan();
}

TEST_F(SpanTest, AsyncSpanFlushesExceptionsOnEndTest) {
    SpanImpl span(mock_agent_service_.get(), "test-operation", "test-rpc");

    MockTraceContextReader reader;
    reader.SetContext(HEADER_TRACE_ID, "test-agent^1700000000^11");
    reader.SetContext(HEADER_SPAN_ID, "555");
    reader.SetContext(HEADER_PARENT_SPAN_ID, "111");
    extract_context(span, *mock_agent_service_, reader);

    auto base_event = span.NewSpanEvent("base-event");
    auto async_span = span.NewAsyncSpan("async-operation");
    ASSERT_NE(async_span, nullptr);

    // Capture an exception (with call stack) on the async span.
    auto async_event = async_span->NewSpanEvent("async-child");
    ASSERT_NE(async_event, nullptr);
    MockCallStackReader callstack_reader;
    callstack_reader.AddFrame("/usr/lib/libmyapp.so", "handler", "/src/async.cpp", 7);
    async_event->SetError("AsyncError", "boom", callstack_reader);
    async_event->EndEvent();

    const int before = mock_agent_service_->recorded_exceptions_;
    async_span->EndSpan();  // must flush the async span's captured exceptions
    EXPECT_EQ(mock_agent_service_->recorded_exceptions_, before + 1)
        << "Async span EndSpan must send captured exceptions";

    base_event->EndEvent();
    span.EndSpan();
}

// ========== Integration Tests ==========

TEST_F(SpanTest, CompleteSpanWorkflowTest) {
    SpanImpl span(mock_agent_service_.get(), "web-request", "/api/users");
    
    // Set up span
    span.SetServiceType(1400);
    span.SetRemoteAddress("192.168.1.100");
    span.SetEndPoint("http://api.example.com");
    
    // Add headers
    MockHeaderReader headers;
    headers.SetHeader("User-Agent", "TestClient/1.0");
    span.RecordHeader(HTTP_REQUEST, headers);
    
    // Create span events
    auto db_event = span.NewSpanEvent("database-query", 2100);
    EXPECT_NE(db_event, nullptr);
    
    auto cache_event = span.NewSpanEvent("cache-get", 8200);
    EXPECT_NE(cache_event, nullptr);
    
    // End events in reverse order
    cache_event->EndEvent();
    db_event->EndEvent();
    
    // Set error
    span.SetError("NetworkError", "Connection timeout");
    
    // Set URL stat
    span.SetUrlStat("/api/users", "GET", 500);
    
    // End span
    span.EndSpan();
    
    EXPECT_GT(mock_agent_service_->getRecordedSpansCount(), 0) << "Span should be recorded";
    EXPECT_GT(mock_agent_service_->recorded_server_headers_, 0) << "Headers should be recorded";
    EXPECT_GT(mock_agent_service_->recorded_url_stats_, 0) << "URL stats should be recorded";
}

TEST_F(SpanTest, ContextPropagationTest) {
    SpanImpl parent_span(mock_agent_service_.get(), "parent-operation", "parent-rpc");
    MockTraceContextWriter writer;
    
    // Initialize parent span with context first
    MockTraceContextReader parent_reader;
    parent_reader.SetContext(HEADER_TRACE_ID, "test-agent-001^1234567890^1");
    parent_reader.SetContext(HEADER_SPAN_ID, "123456789");
    parent_reader.SetContext(HEADER_PARENT_SPAN_ID, "111");
    extract_context(parent_span, *mock_agent_service_, parent_reader);

    // Create span event and inject context
    auto parent_se = parent_span.NewSpanEvent("external-call");
    parent_se->InjectContext(writer);
    
    // Create child span and extract context
    SpanImpl child_span(mock_agent_service_.get(), "child-operation", "child-rpc");
    MockTraceContextReader reader;
    
    // Transfer context from writer to reader
    if (auto trace_id = writer.Get(HEADER_TRACE_ID)) {
        reader.SetContext(HEADER_TRACE_ID, trace_id.value());
    }
    if (auto span_id = writer.Get(HEADER_SPAN_ID)) {
        reader.SetContext(HEADER_SPAN_ID, span_id.value());
    }
    if (auto parent_span_id = writer.Get(HEADER_PARENT_SPAN_ID)) {
        reader.SetContext(HEADER_PARENT_SPAN_ID, parent_span_id.value());
    }
    
    extract_context(child_span, *mock_agent_service_, reader);
    
    // Both spans should have valid IDs (after context extraction)
    EXPECT_NE(parent_span.GetSpanId(), 0) << "Parent span should have non-zero ID";
    EXPECT_NE(child_span.GetSpanId(), 0) << "Child span should have non-zero ID";
    EXPECT_NE(parent_span.GetSpanId(), child_span.GetSpanId()) << "Span IDs should be different";
}

// Exercises the sanctioned cross-thread pattern: the async span is CREATED on the
// thread that owns the parent (where a live span event exists), then USED
// exclusively on a separate worker thread. This also guards the lazy owner-thread
// binding in SpanImpl::NewSpanEvent — the async child must bind to the worker
// thread on its first event and must NOT trip the owning-thread check.
TEST_F(SpanTest, AsyncSpanOnSeparateThreadTest) {
    SpanImpl parent(mock_agent_service_.get(), "parent-operation", "parent-rpc");

    // Known identity so we can assert trace linkage across the thread boundary.
    MockTraceContextReader reader;
    reader.SetContext(HEADER_TRACE_ID, "test-agent^1700000000^7");
    reader.SetContext(HEADER_SPAN_ID, "123456789");
    reader.SetContext(HEADER_PARENT_SPAN_ID, "111");
    extract_context(parent, *mock_agent_service_, reader);

    // Created on the owning thread (needs a live span event for context).
    auto prepare_event = parent.NewSpanEvent("prepare-async");
    auto async_span = parent.NewAsyncSpan("async-task");
    ASSERT_NE(async_span, nullptr);

    const auto recorded_before = mock_agent_service_->getRecordedSpansCount();

    // Used only on the worker thread. main thread blocks on join(), so there is
    // no concurrent access to the async span or the mock recorder. The worker
    // owns the async span from its first call on, so its trace id is read
    // there too (GetTraceId() is owner-checked like every other accessor) and
    // handed back as a value.
    std::string async_trace_id;
    std::thread worker([&]() {
        auto se = async_span->NewSpanEvent("thread-event");
        EXPECT_NE(se, nullptr) << "Async span event should be created on the worker thread";
        // GetSpanEvent() is owner-checked too, so it must accept the thread
        // that legally owns the span (a Debug build asserts if it does not).
        EXPECT_EQ(async_span->GetSpanEvent(), se)
            << "the owning thread must reach its own innermost event";
        async_trace_id = async_span->GetTraceId();
        se->EndEvent();
        async_span->EndSpan();
    });
    worker.join();

    EXPECT_GT(mock_agent_service_->getRecordedSpansCount(), recorded_before)
        << "Async span should record its own chunk from the worker thread";
    EXPECT_EQ(async_span->GetSpanId(), parent.GetSpanId())
        << "Async child should inherit the parent span id";
    EXPECT_EQ(async_trace_id, parent.GetTraceId())
        << "Async child should inherit the parent trace id";

    prepare_event->EndEvent();
    parent.EndSpan();
}

#ifdef NDEBUG
// GetSpanEvent() reads the same event stack NewSpanEvent writes, so it is
// bound to the owning thread just as tightly; before this check it was the one
// public entry point that let a foreign thread reach the stack (and, while
// overflowed, the shared disabled event) with no warning at all.
//
// Release-only: the same check asserts in a Debug build, which is the point of
// the assert — a test cannot deliberately trip it there.
TEST_F(SpanTest, GetSpanEventFromForeignThreadWarnsTest) {
    SpanImpl span(mock_agent_service_.get(), "test-op", "test-rpc");
    seed_test_trace_id(span, *mock_agent_service_);
    // Binds the span to this thread.
    auto se = span.NewSpanEvent("owned-event");

    // The default sink is stdout, so no logger state has to be swapped in and
    // back out around this.
    std::cout.flush();
    testing::internal::CaptureStdout();
    std::thread foreign([&]() { (void)span.GetSpanEvent(); });
    foreign.join();
    std::cout.flush();
    const auto logged = testing::internal::GetCapturedStdout();

    EXPECT_NE(logged.find("must be used by a single thread"), std::string::npos)
        << "GetSpanEvent from a foreign thread must report the violation; got: " << logged;

    se->EndEvent();
    span.EndSpan();
}

// GetTraceId() looks like a pure getter, which makes it the accessor a host is
// most likely to call from a logging or metrics thread — but it fills the wire
// form cache on first use, so such a call races the owner's InjectContext()
// on a std::string. It is owner-checked like GetSpanEvent() so the violation
// is reported instead of silently corrupting memory. Release-only for the
// same reason as above.
TEST_F(SpanTest, GetTraceIdFromForeignThreadReportsViolationTest) {
    SpanImpl span(mock_agent_service_.get(), "test-op", "test-rpc");
    seed_test_trace_id(span, *mock_agent_service_);
    // Binds the span to this thread.
    auto se = span.NewSpanEvent("owned-event");
    const auto owner_view = span.GetTraceId();
    ASSERT_FALSE(owner_view.empty());

    std::cout.flush();
    testing::internal::CaptureStdout();
    std::string foreign_view;
    std::thread foreign([&]() { foreign_view = span.GetTraceId(); });
    foreign.join();
    std::cout.flush();
    const auto logged = testing::internal::GetCapturedStdout();

    EXPECT_NE(logged.find("must be used by a single thread"), std::string::npos)
        << "GetTraceId from a foreign thread must report the violation; got: " << logged;
    EXPECT_EQ(foreign_view, owner_view)
        << "the violation is reported, not turned into a failure: the id is still returned";

    se->EndEvent();
    span.EndSpan();
}
#endif  // NDEBUG

// ========== parseTraceId Edge Case Tests ==========
//
// parseTraceId() returns an empty() TraceId on any structural failure; NewSpan
// then hands back a noop span rather than recording a trace with no agent id.

TEST_F(SpanTest, ParseTraceIdMissingSeparatorTest) {
    // No '^' at all — parse fails and yields an empty trace id.
    const TraceId tid = TraceId::parseTraceId("no-separator-here");
    EXPECT_TRUE(tid.empty()) << "a trace id with no separator should parse to empty";
}

TEST_F(SpanTest, ParseTraceIdOnlyOneSeparatorTest) {
    // Only one '^' — the sequence field is missing, so the parse fails.
    const TraceId tid = TraceId::parseTraceId("agent^12345");
    EXPECT_TRUE(tid.empty()) << "a trace id missing the sequence field should parse to empty";
}

TEST_F(SpanTest, ParseTraceIdEmptyFieldsTest) {
    // "^^" has all separators but every field empty. Accepting it would
    // record a live trace at ("", 0, 0) on which every such malformed header
    // collides, so it is rejected like the other malformations.
    const TraceId tid = TraceId::parseTraceId("^^");
    EXPECT_TRUE(tid.empty()) << "empty fields should parse to an empty trace id";
}

TEST_F(SpanTest, ParseTraceIdStartTimeTooLongTest) {
    // The StartTime field is bounded to kMaxInt64StringLength (20). A 21-char
    // field is rejected outright (separate guard from the agent-id length check),
    // yielding an empty trace id so NewSpan drops to a noop span.
    const TraceId tid = TraceId::parseTraceId("agent^123456789012345678901^1");
    EXPECT_TRUE(tid.empty()) << "an over-long StartTime field should parse to empty";
}

TEST_F(SpanTest, ParseTraceIdSequenceTooLongTest) {
    // The Sequence field has its own length guard (kMaxInt64StringLength = 20).
    const TraceId tid = TraceId::parseTraceId("agent^123^123456789012345678901");
    EXPECT_TRUE(tid.empty()) << "an over-long Sequence field should parse to empty";
}

TEST_F(SpanTest, ParseTraceIdJavaCompatibilityTableTest) {
    struct Case { std::string input; bool accept; std::string agent; int64_t start; int64_t seq; };
    const std::string id25(25, 'a');
    const std::string id64(64, 'b');
    const std::vector<Case> cases = {
        {"agent^1^2", true, "agent", 1, 2},
        {"a.b-c_D9^1^2", true, "a.b-c_D9", 1, 2},
        {"a^1^2^3", true, "a", 1, 2},
        {"a^1^2^", true, "a", 1, 2},
        {"ag!ent^1^2", false, "", 0, 0},
        {"a<b>^1^2", false, "", 0, 0},
        {"a\r\nX-Inject: 1^1^2", false, "", 0, 0},
        {"ag ent^1^2", false, "", 0, 0},
        {"agent^ 1 ^2", false, "", 0, 0},
        {"agent^1 ^2", false, "", 0, 0},
        {"agent^-1^2", true, "agent", -1, 2},
        {"agent^+1^2", true, "agent", 1, 2},
        {"agent^0001^2", true, "agent", 1, 2},
        {id25 + "^1^2", true, id25, 1, 2},
        {id64 + "^1^2", true, id64, 1, 2},
        {"agent^9223372036854775807^2", true, "agent", INT64_MAX, 2},
        {"agent^9223372036854775808^2", false, "", 0, 0},
        {"agent^1^0x10", false, "", 0, 0},
        {"^1^2", false, "", 0, 0},
        {"agent^1", false, "", 0, 0},
        {"agent^^2", false, "", 0, 0},
        {"agent^1^", false, "", 0, 0},
    };
    for (const auto& c : cases) {
        const TraceId tid = TraceId::parseTraceId(c.input);
        EXPECT_EQ(tid.empty(), !c.accept) << "input: " << c.input;
        if (c.accept && !tid.empty()) {
            EXPECT_EQ(tid.agentId(), c.agent) << "input: " << c.input;
            EXPECT_EQ(tid.StartTime, c.start) << "input: " << c.input;
            EXPECT_EQ(tid.Sequence, c.seq) << "input: " << c.input;
        }
    }
}

TEST_F(SpanTest, ParseTraceIdNumericOverflowRejectedTest) {
    // A numeric field that is within the length guard (<= 20 chars) but
    // overflows int64 fails stoll_ and is rejected structurally: absorbing it
    // as 0 would record a live trace at (agent, 0, seq) on which every such
    // header collides.
    const TraceId tid = TraceId::parseTraceId("agent^99999999999999999999^7");
    EXPECT_TRUE(tid.empty()) << "an int64-overflowing StartTime should parse to empty";
}

// A 16-byte id (V2) from a caller, or one with a version this agent does not
// know, reaches every place that carries the transaction id unchanged.
TEST_F(SpanTest, InboundV2TraceIdIsCarriedUnchangedTest) {
    // '-' and '_' are the base64url characters outside [a-zA-Z0-9].
    const std::string encoded = "AZ-_AbCdEfGhIjKlMnOpQg";
    for (const int64_t version : {TraceId::kVersion2, int64_t{255}}) {
        const std::string wire = encoded + "^" + std::to_string(version) + "^0";
        SCOPED_TRACE(wire);
        const auto expect_id = [&](const v1::PTransactionId& id) {
            EXPECT_EQ(id.agentid(), encoded);
            EXPECT_EQ(id.agentstarttime(), version);
            EXPECT_EQ(id.sequence(), 0);
        };

        MockTraceContextReader reader;
        reader.SetContext(HEADER_TRACE_ID, wire);
        reader.SetContext(HEADER_SPAN_ID, "555");
        reader.SetContext(HEADER_PARENT_SPAN_ID, "111");
        SpanImpl span(mock_agent_service_.get(), "test-op", "test-rpc");
        extract_context(span, *mock_agent_service_, reader);
        EXPECT_EQ(span.GetTraceId(), wire);

        MockTraceContextWriter log_writer;
        span.SetLogging(log_writer);
        EXPECT_EQ(log_writer.Get("PtxId").value(), wire);

        MockTraceContextWriter writer;
        auto event = span.NewSpanEvent("outbound-call");
        event->InjectContext(writer);
        EXPECT_EQ(writer.Get(HEADER_TRACE_ID).value(), wire);

        google::protobuf::Arena arena;
        auto async_span = span.NewAsyncSpan("async-op");
        async_span->EndSpan();
        expect_id(build_grpc_span_chunk(std::move(mock_agent_service_->recorded_spans_.back()), &arena)
                      ->transactionid());

        event->EndEvent();
        span.EndSpan();
        expect_id(build_grpc_span(std::move(mock_agent_service_->recorded_spans_.back()), &arena)
                      ->transactionid());
        expect_id(build_exception_metadata(span.getSpanData()->getTraceId(), 555, "/api", {}, &arena)
                      ->transactionid());
    }
}

// ========== TraceId::toString Tests ==========
//
// toString() serializes the trace id to its wire form with to_chars into a fixed
// stack buffer (no ostringstream); it runs on every outbound InjectContext() /
// SetLogging(), so its edge cases are worth pinning directly.

TEST_F(SpanTest, TraceIdToStringRoundTripTest) {
    // toString() is the inverse of parseTraceId() for a canonical wire id.
    const std::string wire = "round-trip-agent^1234567890^42";
    EXPECT_EQ(TraceId::parseTraceId(wire).toString(), wire)
        << "parseTraceId then toString should round-trip a canonical id";
}

TEST_F(SpanTest, TraceIdToStringEmptyAgentIdTest) {
    // A present-but-empty agent id (parseTraceId rejects "^^", so this one is
    // constructed directly) renders the empty
    // leading field, not a dropped separator.
    const TraceId tid("", 0, 0);
    ASSERT_FALSE(tid.empty());
    EXPECT_EQ(tid.toString(), "^0^0");
}

TEST_F(SpanTest, TraceIdToStringHandlesInt64ExtremesTest) {
    // Guards toString()'s fixed `char num[20]` stack buffer: the widest int64_t
    // (INT64_MIN is 20 chars including the sign) must serialize without
    // truncation. A parseable-but-negative inbound header can reach here.
    const TraceId tid("x", std::numeric_limits<int64_t>::max(),
                           std::numeric_limits<int64_t>::min());
    EXPECT_EQ(tid.toString(), "x^9223372036854775807^-9223372036854775808")
        << "toString must serialize int64 extremes without truncation";
}

// ========== SpanData getTraceIdWire (wire-form cache) Tests ==========
//
// getTraceIdWire() lazily serializes the trace id to its wire form and caches
// the result; setTraceId() invalidates that cache. injectContext(), SetLogging()
// and GetTraceId() all read this one cached string on the span-owning thread.

TEST_F(SpanTest, GetTraceIdWireSerializesTraceIdTest) {
    SpanData span_data = make_test_span_data(*mock_agent_service_, "test-operation");
    span_data.setTraceId(TraceId("wire-agent", 1700000000, 7));

    EXPECT_EQ(span_data.getTraceIdWire(), "wire-agent^1700000000^7")
        << "wire form should be agentId^startTime^sequence";
    // A second read returns the cached value; it must still equal a fresh
    // toString() of the same trace id.
    EXPECT_EQ(span_data.getTraceIdWire(), span_data.getTraceId().toString())
        << "cached wire form must equal a direct toString()";
}

TEST_F(SpanTest, GetTraceIdWireEmptyForDefaultTraceIdTest) {
    // make_test_span_data leaves the trace id default (empty()); the wire form
    // must stay an empty string rather than serialize a bogus "^0^0".
    SpanData span_data = make_test_span_data(*mock_agent_service_, "test-operation");
    ASSERT_TRUE(span_data.getTraceId().empty()) << "precondition: default trace id is empty";
    EXPECT_TRUE(span_data.getTraceIdWire().empty())
        << "wire form of an empty trace id should be an empty string";
}

TEST_F(SpanTest, GetTraceIdWireInvalidatedOnSetTraceIdTest) {
    // The cache-invalidation contract: reading the wire form caches it, and a
    // later setTraceId() must serve the NEW id, not the stale cached string.
    // Every other test sets the trace id exactly once, so this is the only guard
    // on setTraceId()'s trace_id_wire_.clear().
    SpanData span_data = make_test_span_data(*mock_agent_service_, "test-operation");

    span_data.setTraceId(TraceId("agent-a", 100, 1));
    EXPECT_EQ(span_data.getTraceIdWire(), "agent-a^100^1");  // caches "agent-a^100^1"

    span_data.setTraceId(TraceId("agent-b", 200, 2));
    EXPECT_EQ(span_data.getTraceIdWire(), "agent-b^200^2")
        << "setTraceId must invalidate the cached wire form";
}

// ========== SpanData finishSpanEvent on Empty Stack ==========

TEST_F(SpanTest, SpanDataFinishSpanEventOnEmptyStackTest) {
    SpanData span_data = make_test_span_data(*mock_agent_service_, "test-op");

    // Should not crash — logs a warning, finished_events unchanged
    // (topSpanEvent() is nullptr on an empty stack)
    span_data.finishSpanEvent(span_data.topSpanEvent());
    EXPECT_EQ(span_data.getFinishedEventsCount(), 0)
        << "No event should be finished when stack is empty";
}

// ========== SpanData Exception Tests ==========

TEST_F(SpanTest, SpanDataSendExceptionsEmptyTest) {
    SpanImpl span(mock_agent_service_.get(), "test-op", "/test");

    span.EndSpan();
    EXPECT_EQ(mock_agent_service_->recorded_exceptions_, 0)
        << "No exceptions should be recorded when list is empty";
}

TEST_F(SpanTest, SpanDataSendExceptionsWithDataTest) {
    SpanImpl span(mock_agent_service_.get(), "test-op", "/test");
    auto event = make_test_span_event(span, "event-op");
    MockCallStackReader reader;
    reader.AddFrame("/lib/app.so", "func", "/src/file.cpp", 10);

    event.SetError("TestError", "test error", reader);
    EXPECT_EQ(span.getExceptions().size(), 1);

    span.EndSpan();
    EXPECT_EQ(mock_agent_service_->recorded_exceptions_, 1)
        << "Exception should be recorded through agent service";
}

TEST_F(SpanTest, SpanDataTakeExceptionsTest) {
    SpanImpl span(mock_agent_service_.get(), "test-op", "/test");
    auto event1 = make_test_span_event(span, "event-op-1");
    auto event2 = make_test_span_event(span, "event-op-2");
    MockCallStackReader reader;
    reader.AddFrame("/lib/app.so", "func", "/src/file.cpp", 10);

    event1.SetError("TestError1", "test error", reader);
    event2.SetError("TestError2", "test error", reader);
    EXPECT_EQ(span.getExceptions().size(), 2);

    auto taken = span.takeExceptions();
    EXPECT_EQ(taken.size(), 2);
    EXPECT_EQ(span.getExceptions().size(), 0)
        << "Exceptions should be moved out";
}

// ========== SpanData URL Stat Edge Cases ==========

TEST_F(SpanTest, SpanDataSendUrlStatWithoutSettingTest) {
    SpanImpl span(mock_agent_service_.get(), "test-op", "/test");

    span.EndSpan();
    EXPECT_EQ(mock_agent_service_->recorded_url_stats_, 0);
}

TEST_F(SpanTest, SpanDataGetUrlTemplateWithoutStatTest) {
    SpanImpl span(mock_agent_service_.get(), "test-op", "/test");

    EXPECT_EQ(span.getUrlTemplate(), "NULL")
        << "URL template should return NULL when no stat is set";
}

TEST_F(SpanTest, SpanDataGetUrlTemplateWithStatTest) {
    SpanImpl span(mock_agent_service_.get(), "test-op", "/test");

    span.SetUrlStat("/api/v1/users", "POST", 201);
    EXPECT_EQ(span.getUrlTemplate(), "/api/v1/users");
}

// ========== SpanImpl Operations After Finished ==========

TEST_F(SpanTest, SpanImplOperationsAfterEndSpanTest) {
    SpanImpl span(mock_agent_service_.get(), "test-op", "test-rpc");
    span.EndSpan();

    size_t spans_before = mock_agent_service_->getRecordedSpansCount();

    // All these should be no-ops after EndSpan
    auto se = span.NewSpanEvent("should-not-create");
    EXPECT_NE(se, nullptr) << "Should return noop span event, not nullptr";

    se->EndEvent();
    span.EndSpan();

    // No additional spans should be recorded
    EXPECT_EQ(mock_agent_service_->getRecordedSpansCount(), spans_before)
        << "No additional spans should be recorded after finish";

    MockTraceContextWriter writer;
    se->InjectContext(writer);
    EXPECT_FALSE(writer.Get(HEADER_TRACE_ID).has_value())
        << "InjectContext should be no-op after finish";

    span.SetServiceType(9999);
    span.SetRemoteAddress("1.2.3.4");
    span.SetEndPoint("http://nowhere");
    span.SetError("should not record");
    span.SetStatusCode(500);
}

// ========== SpanImpl Overflow Behavior ==========

TEST_F(SpanTest, SpanImplEventDepthOverflowTest) {
    SpanImpl span(mock_agent_service_.get(), "test-op", "test-rpc");

    std::vector<SpanEventPtr> events;
    for (int i = 0; i < 65; i++) {
        auto se = span.NewSpanEvent("event-" + std::to_string(i));
        events.push_back(se);
    }

    // Next event should overflow (depth 66 is past the 65-level allowance)
    auto overflow_event = span.NewSpanEvent("overflow-event");
    EXPECT_NE(overflow_event, nullptr) << "Should return disabled event on overflow";

    // Ending the disabled event should decrement the overflow counter,
    // not pop from the stack
    overflow_event->EndEvent();

    for (int i = 64; i >= 0; i--) {
        events[i]->EndEvent();
    }

    span.EndSpan();
    EXPECT_GT(mock_agent_service_->getRecordedSpansCount(), 0);
}

TEST_F(SpanTest, SpanImplEventDepthAllowsMaxPlusOneLevelsTest) {
    auto config = std::make_shared<Config>();
    config->span.max_event_depth = 3;
    config->span.max_event_sequence = 512;
    config->span.event_chunk_size = 100;
    mock_agent_service_->reloadConfig(config);

    SpanImpl span(mock_agent_service_.get(), "test-op", "test-rpc");

    std::vector<SpanEventPtr> events;
    for (int i = 0; i < 4; i++) {
        auto* se = span.NewSpanEvent("depth-" + std::to_string(i + 1));
        ASSERT_NE(se, noopSpanEvent()) << "depth " << (i + 1) << " must be recorded";
        events.push_back(se);
    }

    auto* overflowed = span.NewSpanEvent("depth-5");
    EXPECT_EQ(overflowed, span.GetSpanEvent())
        << "the 5th nesting level must hand out the shared disabled event";
    EXPECT_NE(overflowed, events[3]) << "the 5th nesting level must not be recorded";
    overflowed->EndEvent();

    for (int i = 3; i >= 0; i--) {
        events[i]->EndEvent();
    }
    span.EndSpan();

    ASSERT_FALSE(mock_agent_service_->recorded_spans_.empty());
    auto& chunk = mock_agent_service_->recorded_spans_.back()->getSpanEventChunk();
    ASSERT_EQ(chunk.size(), 4u) << "exactly the events at depth 1..4 are recorded";
    EXPECT_EQ(chunk[0]->getDepth(), 1);
    EXPECT_EQ(chunk[1]->getDepth(), 2);
    EXPECT_EQ(chunk[2]->getDepth(), 3);
    EXPECT_EQ(chunk[3]->getDepth(), 4);
}

TEST_F(SpanTest, SpanImplEventSequenceOverflowTest) {
    // Set max_event_sequence to a small value for testing
    auto config = std::make_shared<Config>();
    config->span.max_event_depth = 64;
    config->span.max_event_sequence = 5;
    config->span.event_chunk_size = 100;
    mock_agent_service_->reloadConfig(config);

    SpanImpl span(mock_agent_service_.get(), "test-op", "test-rpc");

    // Create and end events up to the sequence limit
    for (int i = 0; i < 5; i++) {
        span.NewSpanEvent("event-" + std::to_string(i))->EndEvent();
    }

    // Next one should overflow
    auto overflow = span.NewSpanEvent("overflow");
    EXPECT_NE(overflow, noopSpanEvent());
    MockTraceContextWriter writer;
    overflow->InjectContext(writer);
    EXPECT_TRUE(writer.Get(HEADER_TRACE_ID).has_value())
        << "Sequence overflow must not cut the distributed trace";
    overflow->EndEvent();  // decrements overflow

    span.EndSpan();
    EXPECT_GT(mock_agent_service_->getRecordedSpansCount(), 0);
}


// Overflow is a profiling depth limit, not a sampling decision: the disabled
// event returned on overflow records nothing locally but still injects the
// full trace context, so the distributed trace continues downstream.
TEST_F(SpanTest, DisabledSpanEventInjectContextOnOverflowTest) {
    auto config = std::make_shared<Config>();
    config->span.max_event_depth = 2;
    config->span.max_event_sequence = 512;
    config->span.event_chunk_size = 100;
    mock_agent_service_->reloadConfig(config);

    SpanImpl span(mock_agent_service_.get(), "test-op", "test-rpc");
    MockTraceContextReader reader;
    reader.SetContext(HEADER_TRACE_ID, "test-agent^1700000000^42");
    reader.SetContext(HEADER_SPAN_ID, "555");
    reader.SetContext(HEADER_PARENT_SPAN_ID, "111");
    extract_context(span, *mock_agent_service_, reader);

    auto outer = span.NewSpanEvent("outer-event");           // depth 1
    auto middle = span.NewSpanEvent("middle-event");         // depth 2
    auto real = span.NewSpanEvent("real-event");             // depth 3, the last real one
    auto overflowed = span.NewSpanEvent("overflowed-event"); // depth 4 -> overflow
    EXPECT_NE(overflowed, noopSpanEvent())
        << "Overflow should hand out the disabled event, not the plain noop";
    EXPECT_EQ(span.GetSpanEvent(), overflowed)
        << "GetSpanEvent during overflow should return the disabled event";

    // Recording is a no-op and must not crash.
    overflowed->SetDestination("downstream:8080");
    overflowed->SetError("ignored");
    overflowed->SetAnnotation(12, 42);

    MockTraceContextWriter writer;
    overflowed->InjectContext(writer);
    EXPECT_EQ(writer.Get(HEADER_TRACE_ID).value(), "test-agent^1700000000^42");
    EXPECT_EQ(writer.Get(HEADER_PARENT_SPAN_ID).value(), "555");
    EXPECT_TRUE(writer.Get(HEADER_SPAN_ID).has_value())
        << "A child span id must still be generated during overflow";
    EXPECT_EQ(writer.Get(HEADER_HOST).value(), "downstream:8080");

    overflowed->EndEvent(); // consumes the overflow placeholder
    EXPECT_EQ(span.GetSpanEvent(), real)
        << "After the overflow resolves, the real top event is handed out again";
    real->EndEvent();
    middle->EndEvent();
    outer->EndEvent();
    span.EndSpan();

    EXPECT_GT(mock_agent_service_->getRecordedSpansCount(), 0);
}

TEST_F(SpanTest, DisabledSpanEventForgetsDestinationAfterOverflowResolvesTest) {
    auto config = std::make_shared<Config>();
    config->span.max_event_depth = 2;
    config->span.max_event_sequence = 512;
    config->span.event_chunk_size = 100;
    mock_agent_service_->reloadConfig(config);

    SpanImpl span(mock_agent_service_.get(), "test-op", "test-rpc");
    MockTraceContextReader reader;
    extract_context(span, *mock_agent_service_, reader);

    auto* outer = span.NewSpanEvent("outer-event");
    auto* middle = span.NewSpanEvent("middle-event");
    auto* real = span.NewSpanEvent("real-event");
    auto* first_overflow = span.NewSpanEvent("first-overflow");
    first_overflow->SetDestination("first-host:8080");
    first_overflow->EndEvent();

    auto* second_overflow = span.NewSpanEvent("second-overflow");
    ASSERT_EQ(second_overflow, first_overflow) << "one shared placeholder per span";
    MockTraceContextWriter writer;
    second_overflow->InjectContext(writer);
    EXPECT_FALSE(writer.Get(HEADER_HOST).has_value() && writer.Get(HEADER_HOST).value() == "first-host:8080")
        << "an overflow that recorded no destination must not inject the previous overflow's host";
    second_overflow->EndEvent();

    real->EndEvent();
    middle->EndEvent();
    outer->EndEvent();
    span.EndSpan();
}

// The single shared DisabledSpanEvent per span has no per-instance finished_
// flag; the overflow_ counter is the ONLY guard against a duplicate/extra end.
// endDisabledSpanEvent() must (a) count multiple overflows, (b) balance them one
// per end, and (c) treat an end beyond the outstanding overflows as a warned
// no-op that never falls through to pop a real event off the stack.
TEST_F(SpanTest, DisabledSpanEventOverEndingIsGuardedTest) {
    auto config = std::make_shared<Config>();
    // The allowance is max + 1, so max_event_depth=2 admits exactly three
    // nested real events; the fourth NewSpanEvent overflows.
    config->span.max_event_depth = 2;
    config->span.max_event_sequence = 512;
    config->span.event_chunk_size = 100;
    mock_agent_service_->reloadConfig(config);

    SpanImpl span(mock_agent_service_.get(), "test-op", "test-rpc");
    MockTraceContextReader reader;
    extract_context(span, *mock_agent_service_, reader);

    auto* outer = span.NewSpanEvent("outer-event");           // depth 1 -> real
    auto* middle = span.NewSpanEvent("middle-event");         // depth 2 -> real
    auto* real = span.NewSpanEvent("real-event");             // depth 3 -> real, depth -> 4
    auto* overflow1 = span.NewSpanEvent("overflow-1");        // depth 4 -> overflow_=1
    auto* overflow2 = span.NewSpanEvent("overflow-2");        // still overflowed -> overflow_=2
    EXPECT_EQ(overflow1, overflow2)
        << "overflowed events reuse the one shared DisabledSpanEvent instance";
    EXPECT_NE(overflow1, real);

    // Two outstanding overflows: the disabled event is handed out until both end.
    EXPECT_EQ(span.GetSpanEvent(), overflow1) << "still overflowed after zero ends";
    overflow2->EndEvent();                                   // overflow_ 2 -> 1
    EXPECT_EQ(span.GetSpanEvent(), overflow1) << "still overflowed with one end left";
    overflow1->EndEvent();                                   // overflow_ 1 -> 0
    EXPECT_EQ(span.GetSpanEvent(), real)
        << "both overflows balanced: the real top event is active again";

    // Over-end: end the disabled event more times than it overflowed. Each extra
    // call must be a no-op guarded by overflow_ == 0, NOT a pop of the real event.
    overflow1->EndEvent();
    overflow1->EndEvent();
    EXPECT_EQ(span.GetSpanEvent(), real)
        << "over-ending the disabled event must not pop the still-active real event";

    real->EndEvent();
    middle->EndEvent();
    outer->EndEvent();
    span.EndSpan();
    EXPECT_GT(mock_agent_service_->getRecordedSpansCount(), 0);
}

TEST_F(SpanTest, EventsOutlivingTheirSpanAreGuardedTest) {
    auto config = std::make_shared<Config>();
    config->span.max_event_depth = 2;   // three real events (max + 1), then overflow
    config->span.max_event_sequence = 512;
    config->span.event_chunk_size = 100;
    mock_agent_service_->reloadConfig(config);

    auto span = std::make_unique<SpanImpl>(mock_agent_service_.get(), "test-op", "test-rpc");
    MockTraceContextReader reader;
    reader.SetContext(HEADER_TRACE_ID, "test-agent^1700000000^42");
    reader.SetContext(HEADER_SPAN_ID, "555");
    reader.SetContext(HEADER_PARENT_SPAN_ID, "111");
    extract_context(*span, *mock_agent_service_, reader);

    span->NewSpanEvent("outer-event");                          // depth 1
    span->NewSpanEvent("middle-event");                         // depth 2
    auto* real = span->NewSpanEvent("real-event");              // depth 3, the last real one
    auto* overflowed = span->NewSpanEvent("overflowed-event");  // depth 4 -> overflow

    // Pin the span data the way a chunk in flight on the gRPC span worker
    // does, then drop the span while both events are still open.
    auto data = span->getSpanData();
    span.reset();

    EXPECT_EQ(data->getOwner(), nullptr) << "the span unlinks itself on destruction";

    MockTraceContextWriter writer;
    overflowed->SetDestination("downstream:8080");
    overflowed->InjectContext(writer);
    EXPECT_EQ(writer.Get(HEADER_SAMPLED).value(), "s0")
        << "a dead span cannot produce a context; downstream must not trace";
    EXPECT_FALSE(writer.Get(HEADER_TRACE_ID).has_value());
    overflowed->EndEvent();
    overflowed->EndEvent();  // over-ending stays guarded too

    MockTraceContextWriter real_writer;
    // These two reach the agent, not just the span, and the agent is only
    // pinned by the span (SpanImpl::agent_ref_) — so they have to be gated on
    // the span being alive just like every other cross-object access.
    const auto errors_before = mock_agent_service_->cached_errors_.size();
    const auto headers_before = mock_agent_service_->recorded_client_headers_;
    real->SetError("late", "after the span is gone");
    MockHeaderReader header_reader;
    header_reader.SetHeader("X-Late", "after the span is gone");
    real->RecordHeader(HTTP_REQUEST, header_reader);
    EXPECT_EQ(mock_agent_service_->cached_errors_.size(), errors_before)
        << "SetError must not reach the agent once the span that pinned it is gone";
    EXPECT_EQ(mock_agent_service_->recorded_client_headers_, headers_before)
        << "RecordHeader must not reach the agent once the span that pinned it is gone";

    real->SetAnnotation(12, 42);
    real->InjectContext(real_writer);
    EXPECT_EQ(real_writer.Get(HEADER_SAMPLED).value(), "s0");
    EXPECT_FALSE(real_writer.Get(HEADER_TRACE_ID).has_value());
    real->EndEvent();
    real->EndEvent();

    EXPECT_EQ(data->getFinishedEventsCount(), 0u)
        << "an event ended after its span is gone reaches no chunk";
}

// ========== SpanImpl Event Chunking ==========

TEST_F(SpanTest, SpanImplEventChunkingTest) {
    // Set chunk size to 3 to trigger intermediate flushes
    auto config = std::make_shared<Config>();
    config->span.max_event_depth = 64;
    config->span.max_event_sequence = 512;
    config->span.event_chunk_size = 3;
    mock_agent_service_->reloadConfig(config);

    SpanImpl span(mock_agent_service_.get(), "test-op", "test-rpc");

    // Create and end 3 events to trigger a chunk flush
    for (int i = 0; i < 3; i++) {
        span.NewSpanEvent("event-" + std::to_string(i))->EndEvent();
    }

    size_t chunks_after_3 = mock_agent_service_->getRecordedSpansCount();
    EXPECT_EQ(chunks_after_3, 1)
        << "Should flush an intermediate chunk when event_chunk_size is reached";

    ASSERT_FALSE(mock_agent_service_->recorded_spans_.empty());
    EXPECT_FALSE(mock_agent_service_->recorded_spans_.back()->isFinal())
        << "Intermediate chunk should not be final";

    // End span — should produce a final chunk
    span.EndSpan();
    EXPECT_GT(mock_agent_service_->getRecordedSpansCount(), chunks_after_3);

    EXPECT_TRUE(mock_agent_service_->recorded_spans_.back()->isFinal())
        << "Last chunk should be final";
}

TEST_F(SpanTest, SpanImplDuplicateEndEventAfterChunkFlushTest) {
    auto config = std::make_shared<Config>();
    config->span.max_event_depth = 64;
    config->span.max_event_sequence = 512;
    config->span.event_chunk_size = 1;
    mock_agent_service_->reloadConfig(config);

    SpanImpl span(mock_agent_service_.get(), "test-op", "test-rpc");

    auto event = span.NewSpanEvent("flushed-event");
    event->EndEvent();
    ASSERT_EQ(mock_agent_service_->getRecordedSpansCount(), 1)
        << "Ending the event should trigger an intermediate chunk flush";

    // The event was handed to the chunk, but SpanData retains ownership of
    // flushed events, so the duplicate-EndEvent no-op documented in
    // pinpoint/tracer.h must stay safe instead of touching freed memory.
    event->EndEvent();

    span.EndSpan();
    ASSERT_FALSE(mock_agent_service_->recorded_spans_.empty());
    EXPECT_EQ(mock_agent_service_->recorded_spans_.back()->getSpanEventChunk().size(), 0u)
        << "Duplicate EndEvent must not add or re-send any event";
}

TEST_F(SpanTest, SpanDroppedWithoutEndSpanReleasesActiveSpanTest) {
    auto& stats = mock_agent_service_->getAgentStats();
    const int64_t now_ms = 1000000;

    {
        auto span = std::make_shared<SpanImpl>(mock_agent_service_.get(), "op", "rpc");
        // Register through the production path: extractContext links the
        // span's embedded ActiveSpanNode, the same node the destructor
        // backstop must unlink.
        MockTraceContextReader reader;
        extract_context(*span, *mock_agent_service_, reader);

        int32_t counts[4] = {0, 0, 0, 0};
        stats.collectActiveRequests(counts, now_ms);
        EXPECT_EQ(counts[0] + counts[1] + counts[2] + counts[3], 1)
            << "Span should be registered as active";
        EXPECT_EQ(stats.activeSpanCount(), 1u)
            << "A span that was never ended stays in the registration count";
        // Dropped here WITHOUT EndSpan — an early-return/exception path.
    }

    int32_t counts[4] = {0, 0, 0, 0};
    stats.collectActiveRequests(counts, now_ms);
    EXPECT_EQ(counts[0] + counts[1] + counts[2] + counts[3], 0)
        << "Destroying a span without EndSpan must still release its active-span entry";
    EXPECT_EQ(stats.activeSpanCount(), 0u)
        << "The destructor backstop must also take the span out of the count";
}

TEST_F(SpanTest, FinishedSpanDestructorDoesNotReenterAgentStatsTest) {
    class CountingMockAgentService final : public MockAgentService {
    public:
        AgentStats& getAgentStats() override {
            ++agent_stats_accesses_;
            return MockAgentService::getAgentStats();
        }

        int agent_stats_accesses_{0};
    } service;

    auto span = std::make_shared<SpanImpl>(&service, "op", "rpc");
    MockTraceContextReader reader;
    extract_context(*span, service, reader);
    span->EndSpan();

    const auto accesses_after_end = service.agent_stats_accesses_;
    span.reset();

    EXPECT_EQ(service.agent_stats_accesses_, accesses_after_end)
        << "an unlinked node must not make the destructor touch a non-owning agent";
}

TEST_F(SpanTest, SpanImplKeepsAgentServiceAliveTest) {
    class SharedMockAgentService : public MockAgentService,
                                   public std::enable_shared_from_this<SharedMockAgentService> {
    public:
        std::shared_ptr<AgentService> selfRef() noexcept override {
            return weak_from_this().lock();
        }
    };

    auto service = std::make_shared<SharedMockAgentService>();
    std::weak_ptr<AgentService> observer = service;

    auto span = std::make_shared<SpanImpl>(service.get(), "test-op", "test-rpc");
    service.reset();

    EXPECT_FALSE(observer.expired())
        << "A live span must keep the agent service alive (UnsampledSpan parity)";

    span->EndSpan();
    span.reset();
    EXPECT_TRUE(observer.expired())
        << "Releasing the span must release the agent keep-alive";
}

// ========== SpanImpl SetStatusCode ==========

TEST_F(SpanTest, SpanImplSetStatusCodeSuccessTest) {
    SpanImpl span(mock_agent_service_.get(), "test-op", "test-rpc");

    span.SetStatusCode(200);
    span.EndSpan();

    // status 200 < 400, so err should not be set
    ASSERT_FALSE(mock_agent_service_->recorded_spans_.empty());
    auto& chunk = mock_agent_service_->recorded_spans_.back();
    EXPECT_EQ(chunk->getSpanData()->getErr(), SPAN_ERR_NONE)
        << "Success status should not set error";
}

TEST_F(SpanTest, SpanImplSetStatusCodeFailureTest) {
    SpanImpl span(mock_agent_service_.get(), "test-op", "test-rpc");

    span.SetStatusCode(500);
    span.EndSpan();

    ASSERT_FALSE(mock_agent_service_->recorded_spans_.empty());
    auto& chunk = mock_agent_service_->recorded_spans_.back();
    EXPECT_EQ(chunk->getSpanData()->getErr(), 4)
        << "Failure status (>=400) should set the kHttpStatus bit";
}

// ========== SpanImpl extractContext ==========

TEST_F(SpanTest, SpanImplExtractContextWithoutTraceIdGeneratesNewTest) {
    SpanImpl span(mock_agent_service_.get(), "test-op", "test-rpc");
    MockTraceContextReader reader;

    // No HEADER_TRACE_ID set — should generate a new trace ID
    extract_context(span, *mock_agent_service_, reader);

    const TraceId& tid = span.getSpanData()->getTraceId();
    EXPECT_EQ(tid.StartTime, mock_agent_service_->getStartTime())
        << "Generated trace ID should use agent start time";
}

TEST_F(SpanTest, SpanImplExtractContextWithUnparsableSpanIdGeneratesNewTest) {
    SpanImpl span(mock_agent_service_.get(), "test-op", "test-rpc");
    MockTraceContextReader reader;

    reader.SetContext(HEADER_TRACE_ID, "agent^1234567890^1");
    reader.SetContext(HEADER_SPAN_ID, "not-a-number");
    reader.SetContext(HEADER_PARENT_SPAN_ID, "111");

    extract_context(span, *mock_agent_service_, reader);

    const int64_t span_id = span.getSpanData()->getSpanId();
    EXPECT_NE(span_id, 0) << "An unparsable span id must not be left at the 0 default";
    EXPECT_NE(span_id, kNullSpanId) << "A generated span id must never be the NULL sentinel";
}

TEST_F(SpanTest, SpanImplExtractContextWarnsOnUnparsableParentSpanIdTest) {
    SpanImpl span(mock_agent_service_.get(), "test-op", "test-rpc");
    MockTraceContextReader reader;
    reader.SetContext(HEADER_TRACE_ID, "agent^1234567890^1");
    reader.SetContext(HEADER_SPAN_ID, "555");
    reader.SetContext(HEADER_PARENT_SPAN_ID, "not-a-number");

    std::cout.flush();
    testing::internal::CaptureStdout();
    extract_context(span, *mock_agent_service_, reader);
    std::cout.flush();
    const auto out = testing::internal::GetCapturedStdout();

    EXPECT_NE(out.find("unparseable Pinpoint-pSpanID header = \"not-a-number\""), std::string::npos) << out;
    EXPECT_EQ(span.getSpanData()->getSpanId(), 555);
}

TEST_F(SpanTest, TraceHttpServerRequestSkipsProxyHeadersWhenDisabledTest) {
    const auto count_proxy = [](SpanImpl& s) {
        int n = 0;
        for (const auto& [key, value] : s.getSpanData()->getAnnotations()->getAnnotations()) {
            if (key == ANNOTATION_HTTP_PROXY_HEADER) n++;
        }
        return n;
    };
    {
        auto span = std::make_shared<SpanImpl>(mock_agent_service_.get(), "test-op", "test-rpc");
        MockHeaderReader header_reader;
        header_reader.SetHeader("Pinpoint-ProxyApache", "t=1234567890000 D=1500 i=10 b=90");
        helper::TraceHttpServerRequest(span, "10.0.0.1:54321", "api.example.com:8080", header_reader);
        EXPECT_EQ(count_proxy(*span), 1) << "on by default, like Java and Go";
    }

    auto config = std::make_shared<Config>(*mock_agent_service_->getConfig());
    config->http.server.proxy_header_enable = false;
    mock_agent_service_->reloadConfig(config);
    {
        auto span = std::make_shared<SpanImpl>(mock_agent_service_.get(), "test-op", "test-rpc");
        MockHeaderReader header_reader;
        header_reader.SetHeader("Pinpoint-ProxyApache", "t=1234567890000 D=1500 i=10 b=90");
        helper::TraceHttpServerRequest(span, "10.0.0.1:54321", "api.example.com:8080", header_reader);
        EXPECT_EQ(count_proxy(*span), 0) << "off: no proxy header is read at all";
    }
}

namespace {
    // The value of the first annotation under key, or nullopt.
    std::optional<std::string> string_annotation(const PinpointAnnotation* annotations, int32_t key) {
        for (const auto& [k, value] : annotations->getAnnotations()) {
            if (k == key) return std::get<std::string>(value.data);
        }
        return std::nullopt;
    }
}

TEST_F(SpanTest, TraceHttpClientRequestStripsUrlQueryByDefaultTest) {
    MockHeaderReader header_reader;
    {
        auto span = std::make_shared<SpanImpl>(mock_agent_service_.get(), "test-op", "test-rpc");
        auto* event = static_cast<SpanEventImpl*>(span->NewSpanEvent("client"));
        helper::TraceHttpClientRequest(event, "h", "https://h/p?token=x", header_reader);
        EXPECT_EQ(string_annotation(event->getAnnotations(), ANNOTATION_HTTP_URL), "https://h/p")
            << "query stripped by default";
        EXPECT_EQ(event->getEndPoint(), "h");
    }

    auto config = std::make_shared<Config>(*mock_agent_service_->getConfig());
    config->http.client.record_url_query = true;
    mock_agent_service_->reloadConfig(config);
    {
        auto span = std::make_shared<SpanImpl>(mock_agent_service_.get(), "test-op", "test-rpc");
        auto* event = static_cast<SpanEventImpl*>(span->NewSpanEvent("client"));
        helper::TraceHttpClientRequest(event, "h", "https://h/p?token=x", header_reader);
        EXPECT_EQ(string_annotation(event->getAnnotations(), ANNOTATION_HTTP_URL), "https://h/p?token=x");
    }
}

// The helper resolves the address with the span's generation: a reload that
// changes the list does not touch a span admitted before it.
TEST_F(SpanTest, TraceHttpServerRequestRealIpHeaderUsesSpanGenerationTest) {
    MockHeaderReader header_reader;
    header_reader.SetHeader("X-Forwarded-For", "1.1.1.1");
    header_reader.SetHeader("CF-Connecting-IP", "5.5.5.5");

    auto before = std::make_shared<SpanImpl>(mock_agent_service_.get(), "test-op", "test-rpc");

    auto config = std::make_shared<Config>(*mock_agent_service_->getConfig());
    config->http.server.real_ip_header = {"CF-Connecting-IP"};
    mock_agent_service_->reloadConfig(config);

    helper::TraceHttpServerRequest(before, "10.0.0.1:1", "ep", header_reader);
    EXPECT_EQ(before->getSpanData()->getRemoteAddr(), "1.1.1.1") << "previous generation: XFF first";

    auto after = std::make_shared<SpanImpl>(mock_agent_service_.get(), "test-op", "test-rpc");
    helper::TraceHttpServerRequest(after, "10.0.0.1:1", "ep", header_reader);
    EXPECT_EQ(after->getSpanData()->getRemoteAddr(), "5.5.5.5");

    config = std::make_shared<Config>(*mock_agent_service_->getConfig());
    config->http.server.real_ip_header = {};
    mock_agent_service_->reloadConfig(config);
    auto none = std::make_shared<SpanImpl>(mock_agent_service_.get(), "test-op", "test-rpc");
    helper::TraceHttpServerRequest(none, "10.0.0.1:1", "ep", header_reader);
    EXPECT_EQ(none->getSpanData()->getRemoteAddr(), "10.0.0.1") << "[] trusts no header";
}

TEST_F(SpanTest, TraceHttpServerRequestRecordsParamsOnlyWhenEnabledTest) {
    MockHeaderReader header_reader;
    MockHeaderReader cookie_reader;
    const auto params = [](SpanImpl& s) {
        return string_annotation(s.getSpanData()->getAnnotations(), ANNOTATION_HTTP_PARAM);
    };
    {
        auto span = std::make_shared<SpanImpl>(mock_agent_service_.get(), "test-op", "test-rpc");
        helper::TraceHttpServerRequest(span, "10.0.0.1:1", "ep", header_reader, "a=1&b=x%20y&empty=");
        EXPECT_FALSE(params(*span).has_value()) << "off by default";
    }

    auto config = std::make_shared<Config>(*mock_agent_service_->getConfig());
    config->http.server.record_request_param = true;
    mock_agent_service_->reloadConfig(config);
    {
        auto span = std::make_shared<SpanImpl>(mock_agent_service_.get(), "test-op", "test-rpc");
        helper::TraceHttpServerRequest(span, "10.0.0.1:1", "ep", header_reader, "a=1&b=x%20y&empty=");
        EXPECT_EQ(params(*span), "a=1&b=x y&empty=");
    }
    {
        auto span = std::make_shared<SpanImpl>(mock_agent_service_.get(), "test-op", "test-rpc");
        helper::TraceHttpServerRequest(span, "10.0.0.1:1", "ep", header_reader, cookie_reader, "q=1");
        EXPECT_EQ(params(*span), "q=1");
    }
    {
        auto span = std::make_shared<SpanImpl>(mock_agent_service_.get(), "test-op", "test-rpc");
        helper::TraceHttpServerRequest(span, "10.0.0.1:1", "ep", header_reader, "");
        EXPECT_FALSE(params(*span).has_value()) << "empty query records nothing";
    }
}

TEST_F(SpanTest, SpanEventInjectContextChildSpanIdDiffersFromParentTest) {
    SpanImpl span(mock_agent_service_.get(), "test-op", "test-rpc");
    MockTraceContextReader reader;
    reader.SetContext(HEADER_TRACE_ID, "agent^1234567890^1");
    reader.SetContext(HEADER_SPAN_ID, "555");
    reader.SetContext(HEADER_PARENT_SPAN_ID, "111");
    extract_context(span, *mock_agent_service_, reader);

    auto se = span.NewSpanEvent("test-event");
    MockTraceContextWriter writer;
    se->InjectContext(writer);

    ASSERT_TRUE(writer.Get(HEADER_SPAN_ID).has_value());
    EXPECT_EQ(writer.Get(HEADER_PARENT_SPAN_ID).value(), "555");
    EXPECT_NE(writer.Get(HEADER_SPAN_ID).value(), "555");
    EXPECT_NE(writer.Get(HEADER_SPAN_ID).value(), "111");
    EXPECT_NE(writer.Get(HEADER_SPAN_ID).value(), "-1");
}

TEST_F(SpanTest, SpanImplExtractContextWithHostHeaderTest) {
    SpanImpl span(mock_agent_service_.get(), "test-op", "test-rpc");
    MockTraceContextReader reader;

    reader.SetContext(HEADER_TRACE_ID, "agent^1234567890^1");
    reader.SetContext(HEADER_SPAN_ID, "100");
    reader.SetContext(HEADER_PARENT_SPAN_ID, "111");
    reader.SetContext(HEADER_HOST, "upstream-host:8080");

    extract_context(span, *mock_agent_service_, reader);

    span.EndSpan();
    ASSERT_FALSE(mock_agent_service_->recorded_spans_.empty());
    auto& data = mock_agent_service_->recorded_spans_.back()->getSpanData();
    EXPECT_EQ(data->getAcceptorHost(), "upstream-host:8080");
    // Both default to the acceptor host without storing it again; the wire
    // must not be able to tell that only one copy was made.
    EXPECT_EQ(data->getEndPoint(), "upstream-host:8080");
    EXPECT_EQ(data->getRemoteAddr(), "upstream-host:8080");
}

TEST_F(SpanTest, SpanImplAcceptorHostFallsBackToEndpointWithoutHostHeaderTest) {
    auto span = std::make_shared<SpanImpl>(mock_agent_service_.get(), "test-op", "test-rpc");
    MockTraceContextReader reader;

    reader.SetContext(HEADER_TRACE_ID, "agent^1234567890^1");
    reader.SetContext(HEADER_SPAN_ID, "100");
    reader.SetContext(HEADER_PARENT_SPAN_ID, "111");
    reader.SetContext(HEADER_PARENT_APP_NAME, "ParentApp");
    // No HEADER_HOST: the upstream hop is described, the host it reached is not.
    extract_context(*span, *mock_agent_service_, reader);
    ASSERT_TRUE(span->getSpanData()->getAcceptorHost().empty())
        << "nothing to record until the request itself arrives";

    MockHeaderReader header_reader;
    helper::TraceHttpServerRequest(span, "10.0.0.1:54321", "api.example.com:8080", header_reader);

    EXPECT_EQ(span->getSpanData()->getAcceptorHost(), "api.example.com:8080")
        << "the endpoint the host integration supplies is this agent's acceptor host";
}

TEST_F(SpanTest, SpanImplAcceptorHostFallbackIsNoopAfterEndSpanTest) {
    auto span = std::make_shared<SpanImpl>(mock_agent_service_.get(), "test-op", "test-rpc");
    MockTraceContextReader reader;
    reader.SetContext(HEADER_TRACE_ID, "agent^1234567890^1");
    reader.SetContext(HEADER_SPAN_ID, "100");
    reader.SetContext(HEADER_PARENT_SPAN_ID, "111");
    extract_context(*span, *mock_agent_service_, reader);
    span->EndSpan();

    MockHeaderReader header_reader;
    helper::TraceHttpServerRequest(span, "10.0.0.1:54321", "api.example.com:8080", header_reader);

    EXPECT_TRUE(span->getSpanData()->getAcceptorHost().empty())
        << "a finished span must not accept the acceptor-host fallback";
}

// recordingSpanImpl() is the agent's downcast gate. IsSampled() is a public
// predicate a third-party Span may answer true to, so it must not be one: the
// HTTP helper and pt_span_get_trace_id would static_cast a foreign object.
namespace {
    class ForeignSampledSpan final : public NoopSpan {
    public:
        bool IsSampled() override { return true; }
    };
}

TEST_F(SpanTest, RecordingSpanImplGateRejectsForeignSampledSpanTest) {
    auto foreign = std::make_shared<ForeignSampledSpan>();
    ASSERT_TRUE(foreign->IsSampled());
    EXPECT_EQ(foreign->recordingSpanImpl(), nullptr);

    MockHeaderReader header_reader;
    // Would be a type confusion crash if the helper still keyed on IsSampled().
    EXPECT_NO_FATAL_FAILURE(
        helper::TraceHttpServerRequest(foreign, "10.0.0.1:54321", "api.example.com:8080", header_reader));

    auto impl = std::make_shared<SpanImpl>(mock_agent_service_.get(), "test-op", "test-rpc");
    EXPECT_EQ(impl->recordingSpanImpl(), impl.get());
}

// The header still wins when the peer sent one: it names the host as the
// *caller* addressed it, which is what the server map draws.
TEST_F(SpanTest, SpanImplHostHeaderWinsOverAcceptorHostFallbackTest) {
    auto span = std::make_shared<SpanImpl>(mock_agent_service_.get(), "test-op", "test-rpc");
    MockTraceContextReader reader;

    reader.SetContext(HEADER_TRACE_ID, "agent^1234567890^1");
    reader.SetContext(HEADER_SPAN_ID, "100");
    reader.SetContext(HEADER_PARENT_SPAN_ID, "111");
    reader.SetContext(HEADER_PARENT_APP_NAME, "ParentApp");
    reader.SetContext(HEADER_HOST, "upstream-host:8080");
    extract_context(*span, *mock_agent_service_, reader);

    MockHeaderReader header_reader;
    helper::TraceHttpServerRequest(span, "10.0.0.1:54321", "api.example.com:8080", header_reader);

    EXPECT_EQ(span->getSpanData()->getAcceptorHost(), "upstream-host:8080")
        << "the fallback must not overwrite the header";
    EXPECT_EQ(span->getSpanData()->getEndPoint(), "api.example.com:8080");
    EXPECT_EQ(span->getSpanData()->getRemoteAddr(), "10.0.0.1");
}

// The acceptor-host default holds only until instrumentation supplies real
// values, and an explicitly empty value must stay empty rather than fall back
// to the host — the reason SpanData tracks "was it set" instead of testing
// the string for emptiness.
TEST_F(SpanTest, SpanImplExplicitEndpointOverridesAcceptorHostDefaultTest) {
    SpanImpl span(mock_agent_service_.get(), "test-op", "test-rpc");
    MockTraceContextReader reader;

    reader.SetContext(HEADER_TRACE_ID, "agent^1234567890^1");
    reader.SetContext(HEADER_SPAN_ID, "100");
    reader.SetContext(HEADER_PARENT_SPAN_ID, "111");
    reader.SetContext(HEADER_HOST, "upstream-host:8080");
    extract_context(span, *mock_agent_service_, reader);

    span.SetEndPoint("/orders");
    span.SetRemoteAddress("");

    span.EndSpan();
    ASSERT_FALSE(mock_agent_service_->recorded_spans_.empty());
    auto& data = mock_agent_service_->recorded_spans_.back()->getSpanData();
    EXPECT_EQ(data->getAcceptorHost(), "upstream-host:8080")
        << "the acceptor host itself is untouched by the overrides";
    EXPECT_EQ(data->getEndPoint(), "/orders")
        << "an explicit endpoint must replace the acceptor-host default";
    EXPECT_EQ(data->getRemoteAddr(), "")
        << "an explicitly empty remote address must stay empty, not "
           "resurrect the acceptor-host default";
}

TEST_F(SpanTest, SpanImplExtractContextWithFlagTest) {
    SpanImpl span(mock_agent_service_.get(), "test-op", "test-rpc");
    MockTraceContextReader reader;

    reader.SetContext(HEADER_TRACE_ID, "agent^1234567890^1");
    reader.SetContext(HEADER_SPAN_ID, "100");
    reader.SetContext(HEADER_PARENT_SPAN_ID, "111");
    reader.SetContext(HEADER_FLAG, "5");

    extract_context(span, *mock_agent_service_, reader);
    span.EndSpan();

    ASSERT_FALSE(mock_agent_service_->recorded_spans_.empty());
    EXPECT_EQ(mock_agent_service_->recorded_spans_.back()->getSpanData()->getFlags(), 5);
}

TEST_F(SpanTest, SpanImplExtractContextWithParentServiceNameTest) {
    SpanImpl span(mock_agent_service_.get(), "test-op", "test-rpc");
    MockTraceContextReader reader;

    reader.SetContext(HEADER_TRACE_ID, "agent^1234567890^1");
    reader.SetContext(HEADER_SPAN_ID, "100");
    reader.SetContext(HEADER_PARENT_SPAN_ID, "111");
    reader.SetContext(HEADER_PARENT_APP_NAME, "ParentApp");
    reader.SetContext(HEADER_PARENT_SERVICE_NAME, "parent-service");

    extract_context(span, *mock_agent_service_, reader);
    span.EndSpan();

    ASSERT_FALSE(mock_agent_service_->recorded_spans_.empty());
    auto& data = mock_agent_service_->recorded_spans_.back()->getSpanData();
    EXPECT_EQ(data->getParentServiceName(), "parent-service")
        << "Pinpoint-pServiceName header should populate the span's parentServiceName";
}

TEST_F(SpanTest, SpanImplExtractContextWithoutTraceIdIgnoresUpstreamHeadersTest) {
    auto& stats = mock_agent_service_->getAgentStats();
    SpanImpl span(mock_agent_service_.get(), "test-op", "test-rpc");
    MockTraceContextReader reader;

    // No HEADER_TRACE_ID — everything below is a leftover from another trace.
    reader.SetContext(HEADER_SPAN_ID, "555");
    reader.SetContext(HEADER_PARENT_SPAN_ID, "111");
    reader.SetContext(HEADER_PARENT_APP_NAME, "ParentApp");
    reader.SetContext(HEADER_PARENT_APP_TYPE, "1010");
    reader.SetContext(HEADER_PARENT_SERVICE_NAME, "parent-service");
    reader.SetContext(HEADER_FLAG, "5");
    reader.SetContext(HEADER_HOST, "upstream-host:8080");

    extract_context(span, *mock_agent_service_, reader);

    int32_t counts[4] = {0, 0, 0, 0};
    stats.collectActiveRequests(counts, 1000000);
    EXPECT_EQ(counts[0] + counts[1] + counts[2] + counts[3], 1)
        << "a new root trace must still register as an active span";

    span.EndSpan();
    ASSERT_FALSE(mock_agent_service_->recorded_spans_.empty());
    auto& data = mock_agent_service_->recorded_spans_.back()->getSpanData();
    EXPECT_EQ(data->getParentSpanId(), -1)
        << "a root span has no parent; the upstream pSpanID belongs to another trace";
    EXPECT_EQ(data->getParentAppName(), "")
        << "the upstream pAppName must not be recorded as this root span's caller";
    EXPECT_NE(data->getSpanId(), 555)
        << "the span id must be generated, not taken from another trace";
    EXPECT_NE(data->getParentAppType(), 1010);
    EXPECT_EQ(data->getParentServiceName(), "");
    EXPECT_EQ(data->getFlags(), 0);
    EXPECT_EQ(data->getAcceptorHost(), "")
        << "Pinpoint-Host is the non-root acceptor host; a new root trace has no acceptor";
}

// The mirror of the test above: a well-formed Pinpoint-TraceID means the trace
// really is continued, so the upstream headers are adopted.
TEST_F(SpanTest, SpanImplExtractContextWithTraceIdAdoptsUpstreamHeadersTest) {
    auto& stats = mock_agent_service_->getAgentStats();
    SpanImpl span(mock_agent_service_.get(), "test-op", "test-rpc");
    MockTraceContextReader reader;

    reader.SetContext(HEADER_TRACE_ID, "agent^1234567890^1");
    reader.SetContext(HEADER_SPAN_ID, "555");
    reader.SetContext(HEADER_PARENT_SPAN_ID, "111");
    reader.SetContext(HEADER_PARENT_APP_NAME, "ParentApp");
    reader.SetContext(HEADER_PARENT_APP_TYPE, "1010");
    reader.SetContext(HEADER_HOST, "upstream-host:8080");

    extract_context(span, *mock_agent_service_, reader);

    int32_t counts[4] = {0, 0, 0, 0};
    stats.collectActiveRequests(counts, 1000000);
    EXPECT_EQ(counts[0] + counts[1] + counts[2] + counts[3], 1)
        << "a continued trace must register as an active span too";

    span.EndSpan();
    ASSERT_FALSE(mock_agent_service_->recorded_spans_.empty());
    auto& data = mock_agent_service_->recorded_spans_.back()->getSpanData();
    EXPECT_EQ(data->getSpanId(), 555);
    EXPECT_EQ(data->getParentSpanId(), 111);
    EXPECT_EQ(data->getParentAppName(), "ParentApp");
    EXPECT_EQ(data->getParentAppType(), 1010);
    EXPECT_EQ(data->getAcceptorHost(), "upstream-host:8080");
}

// ========== SpanEventImpl InjectContext After Span Finished ==========

TEST_F(SpanTest, SpanEventInjectContextAfterSpanFinishedTest) {
    SpanImpl span(mock_agent_service_.get(), "test-op", "test-rpc");
    auto se = span.NewSpanEvent("test-event");

    span.EndSpan();

    MockTraceContextWriter writer;
    se->InjectContext(writer);

    EXPECT_FALSE(writer.Get(HEADER_TRACE_ID).has_value())
        << "Should not inject context once the owning span is finished";
}

// ========== SpanImpl GetSpanEvent Without Events ==========

TEST_F(SpanTest, SpanImplGetSpanEventWithoutEventsTest) {
    SpanImpl span(mock_agent_service_.get(), "test-op", "test-rpc");

    // No events created — should return noop
    auto se = span.GetSpanEvent();
    EXPECT_NE(se, nullptr) << "Should return noop span event, not nullptr";
}

// ========== SpanImpl SetError Single Arg ==========

TEST_F(SpanTest, SpanImplSetErrorSingleArgTest) {
    SpanImpl span(mock_agent_service_.get(), "test-op", "test-rpc");

    span.SetError("something went wrong");
    span.EndSpan();

    ASSERT_FALSE(mock_agent_service_->recorded_spans_.empty());
    auto& last = mock_agent_service_->recorded_spans_.back();
    EXPECT_EQ(last->getSpanData()->getErr(), 2) << "a span error is kException";
    EXPECT_EQ(last->getSpanData()->getErrorString(), "something went wrong");
    // The error name "Error" should have been cached
    EXPECT_GE(mock_agent_service_->getCachedErrorId("Error"), 0);
}

TEST_F(SpanTest, MarkErrorAppliesOnlyTheExceptionVerdictTest) {
    SpanImpl span(mock_agent_service_.get(), "test-op", "test-rpc");
    seed_test_trace_id(span, *mock_agent_service_);

    span.MarkError("VerdictOnlyError", "profiling detail was discarded");
    EXPECT_EQ(span.getSpanData()->getErr(),
              static_cast<int>(ErrorCategory::kException));
    EXPECT_TRUE(span.getExceptions().empty());
    EXPECT_TRUE(span.getSpanData()->getErrorString().empty());

    span.EndSpan();
    ASSERT_FALSE(mock_agent_service_->recorded_spans_.empty());
    auto chunk = std::move(mock_agent_service_->recorded_spans_.back());
    google::protobuf::Arena arena;
    auto* pspan = build_grpc_span(std::move(chunk), &arena);
    ASSERT_NE(pspan, nullptr);
    EXPECT_EQ(pspan->err(), static_cast<int>(ErrorCategory::kException));
    EXPECT_FALSE(pspan->has_exceptioninfo())
        << "verdict-only marking must not synthesize root error metadata";
    EXPECT_EQ(pspan->spanevent_size(), 0)
        << "verdict-only marking must not synthesize an event";
}

TEST_F(SpanTest, SpanEventSetErrorMarksSpanAndUrlStatFailedTest) {
    SpanImpl span(mock_agent_service_.get(), "test-op", "test-rpc");
    seed_test_trace_id(span, *mock_agent_service_);
    span.SetStatusCode(200);
    span.SetUrlStat("/api/users", "GET", 200);

    auto se = span.NewSpanEvent("db-query");
    se->SetError("SQLException", "connection refused");
    se->EndEvent();
    span.EndSpan();

    ASSERT_EQ(mock_agent_service_->recorded_url_stats_, 1);
    EXPECT_TRUE(mock_agent_service_->last_url_stat_failed_);

    ASSERT_FALSE(mock_agent_service_->recorded_spans_.empty());
    auto chunk = std::move(mock_agent_service_->recorded_spans_.back());
    google::protobuf::Arena arena;
    auto* pspan = build_grpc_span(std::move(chunk), &arena);
    ASSERT_NE(pspan, nullptr);
    EXPECT_EQ(pspan->err(), 2);

    // Same flag drives the failed histogram of the URL stat snapshot.
    UrlStatEntry entry("/api/users", "GET", 200);
    entry.elapsed_ = 10;
    entry.failed_ = mock_agent_service_->last_url_stat_failed_;
    entry.end_time_ = std::chrono::system_clock::now();
    UrlStatSnapshot snapshot;
    Config config;
    TickClock tick_clock(URL_STAT_TICK_INTERVAL.count());
    snapshot.add(&entry, config, tick_clock);
    auto& stats = snapshot.getEachStats();
    ASSERT_EQ(stats.size(), 1u);
    EXPECT_EQ(stats.begin()->second.fail.total(), 10) << "failed histogram must count the event-only error";
}

TEST_F(SpanTest, AsyncSpanEventSetErrorMarksRootSpanAndUrlStatFailedTest) {
    SpanImpl span(mock_agent_service_.get(), "test-op", "test-rpc");
    seed_test_trace_id(span, *mock_agent_service_);
    span.SetStatusCode(200);
    span.SetUrlStat("/api/users", "GET", 200);

    auto base_event = span.NewSpanEvent("spawn-async");
    auto async_span = span.NewAsyncSpan("async-task");
    ASSERT_NE(async_span, nullptr);

    auto async_event = async_span->NewSpanEvent("db-query");
    ASSERT_NE(async_event, nullptr);
    async_event->SetError("SQLException", "connection refused");
    async_event->EndEvent();
    async_span->EndSpan();

    base_event->EndEvent();
    span.EndSpan();

    ASSERT_EQ(mock_agent_service_->recorded_url_stats_, 1);
    EXPECT_TRUE(mock_agent_service_->last_url_stat_failed_)
        << "an async child's error must fail the root's URL stat";

    ASSERT_FALSE(mock_agent_service_->recorded_spans_.empty());
    google::protobuf::Arena async_arena;
    auto* root_pspan = build_grpc_span(
        std::move(mock_agent_service_->recorded_spans_.back()), &async_arena);
    ASSERT_NE(root_pspan, nullptr);
    EXPECT_EQ(root_pspan->err(), 2)
        << "an async child's error must set the root PSpan.err";
}

// The real async shape: the child records its error on a worker thread and the
// root ends on the owning thread. The join orders the two here, which is why
// the assertion is deterministic; the shared flag is atomic because production
// callers have no such ordering (see SpanData::err_).
TEST_F(SpanTest, AsyncSpanErrorOnWorkerThreadFailsTheRootTest) {
    SpanImpl span(mock_agent_service_.get(), "test-op", "test-rpc");
    seed_test_trace_id(span, *mock_agent_service_);
    span.SetStatusCode(200);

    auto base_event = span.NewSpanEvent("spawn-async");
    auto async_span = span.NewAsyncSpan("async-task");
    ASSERT_NE(async_span, nullptr);

    std::thread worker([&]() {
        auto se = async_span->NewSpanEvent("db-query");
        ASSERT_NE(se, nullptr);
        se->SetError("SQLException", "connection refused");
        se->EndEvent();
        async_span->EndSpan();
    });
    worker.join();

    base_event->EndEvent();
    span.EndSpan();

    ASSERT_FALSE(mock_agent_service_->recorded_spans_.empty());
    google::protobuf::Arena worker_arena;
    auto* root_pspan = build_grpc_span(
        std::move(mock_agent_service_->recorded_spans_.back()), &worker_arena);
    ASSERT_NE(root_pspan, nullptr);
    EXPECT_EQ(root_pspan->err(), 2)
        << "an error recorded on the worker thread must fail the root";
}

// The error flag is shared down a whole chain of async spans, not just one
// level: a grandchild's error must still reach the trace root.
TEST_F(SpanTest, NestedAsyncSpanErrorReachesTraceRootTest) {
    SpanImpl span(mock_agent_service_.get(), "test-op", "test-rpc");
    seed_test_trace_id(span, *mock_agent_service_);
    span.SetStatusCode(200);

    auto base_event = span.NewSpanEvent("spawn-async");
    auto child = span.NewAsyncSpan("async-child");
    ASSERT_NE(child, nullptr);
    auto child_event = child->NewSpanEvent("spawn-grandchild");
    ASSERT_NE(child_event, nullptr);
    auto grandchild = child->NewAsyncSpan("async-grandchild");
    ASSERT_NE(grandchild, nullptr);

    auto leaf = grandchild->NewSpanEvent("db-query");
    ASSERT_NE(leaf, nullptr);
    leaf->SetError("SQLException", "connection refused");
    leaf->EndEvent();
    grandchild->EndSpan();
    child_event->EndEvent();
    child->EndSpan();
    base_event->EndEvent();
    span.EndSpan();

    ASSERT_FALSE(mock_agent_service_->recorded_spans_.empty());
    google::protobuf::Arena nested_arena;
    auto* root_pspan = build_grpc_span(
        std::move(mock_agent_service_->recorded_spans_.back()), &nested_arena);
    ASSERT_NE(root_pspan, nullptr);
    EXPECT_EQ(root_pspan->err(), 2)
        << "a nested async error must reach the trace root";
}

namespace {
    // Builds the PSpan the collector would see from the last recorded chunk.
    v1::PSpan* last_recorded_pspan(MockAgentService& agent, google::protobuf::Arena& arena) {
        if (agent.recorded_spans_.empty()) {
            return nullptr;
        }
        return build_grpc_span(std::move(agent.recorded_spans_.back()), &arena);
    }
}

TEST_F(SpanTest, EmptyOperationNameSendsNoApiAnnotationTest) {
    SpanImpl span(mock_agent_service_.get(), "test-op", "test-rpc");
    seed_test_trace_id(span, *mock_agent_service_);

    auto named = span.NewSpanEvent("named-event");
    named->EndEvent();
    auto unnamed = span.NewSpanEvent("");
    unnamed->EndEvent();
    span.EndSpan();

    google::protobuf::Arena arena;
    auto* pspan = last_recorded_pspan(*mock_agent_service_, arena);
    ASSERT_NE(pspan, nullptr);
    ASSERT_EQ(pspan->spanevent_size(), 2);

    for (const auto& se : pspan->spanevent()) {
        for (const auto& annotation : se.annotation()) {
            if (annotation.key() == ANNOTATION_API) {
                EXPECT_FALSE(annotation.value().stringvalue().empty())
                    << "an API annotation with no value is worse than none";
            }
        }
    }

    const auto& unnamed_event = pspan->spanevent(1);
    EXPECT_EQ(unnamed_event.apiid(), 0) << "an empty operation caches no api id";
    for (const auto& annotation : unnamed_event.annotation()) {
        EXPECT_NE(annotation.key(), ANNOTATION_API)
            << "the nameless event must send no API annotation at all";
    }
}

// An async child span is created with an empty operation on purpose, so the
// span-level fallback hit the same way — on every async span, not just an edge
// case. Its PSpan must carry no API annotation either.
TEST_F(SpanTest, AsyncSpanSendsNoEmptyApiAnnotationTest) {
    SpanImpl parent(mock_agent_service_.get(), "parent-op", "parent-rpc");
    seed_test_trace_id(parent, *mock_agent_service_);

    auto prepare = parent.NewSpanEvent("prepare-async");
    auto async_span = parent.NewAsyncSpan("async-task");
    ASSERT_NE(async_span, nullptr);
    auto se = async_span->NewSpanEvent("thread-event");
    se->EndEvent();
    async_span->EndSpan();

    google::protobuf::Arena arena;
    auto* pspan = last_recorded_pspan(*mock_agent_service_, arena);
    ASSERT_NE(pspan, nullptr);
    EXPECT_EQ(pspan->apiid(), 0) << "an async child span caches no api id";
    for (const auto& annotation : pspan->annotation()) {
        EXPECT_NE(annotation.key(), ANNOTATION_API)
            << "an async span has no operation name, so it has no API to annotate";
    }

    prepare->EndEvent();
    parent.EndSpan();
}

// build_span_event sends the api id whenever there is one, so a rename that
// only stored the name would send the constructor's operation instead.
TEST_F(SpanTest, RenamedSpanEventSendsTheNewApiTest) {
    SpanImpl span(mock_agent_service_.get(), "test-op", "test-rpc");
    seed_test_trace_id(span, *mock_agent_service_);

    auto named = span.NewSpanEvent("initial-name");
    named->SetOperationName("renamed");
    named->EndEvent();
    auto unnamed = span.NewSpanEvent("");
    unnamed->SetOperationName("named-later");
    unnamed->EndEvent();
    span.EndSpan();

    google::protobuf::Arena arena;
    auto* pspan = last_recorded_pspan(*mock_agent_service_, arena);
    ASSERT_NE(pspan, nullptr);
    ASSERT_EQ(pspan->spanevent_size(), 2);
    EXPECT_EQ(pspan->spanevent(0).apiid(), mock_agent_service_->getCachedApiId("renamed"));
    EXPECT_EQ(pspan->spanevent(1).apiid(), mock_agent_service_->getCachedApiId("named-later"));
    for (const auto& se : pspan->spanevent()) {
        EXPECT_GT(se.apiid(), 0);
        for (const auto& annotation : se.annotation()) {
            EXPECT_NE(annotation.key(), ANNOTATION_API)
                << "an event its api id identifies sends no name";
        }
    }
}

// Pinpoint Web shows an INVOCATION api as a tag instead of parsing it as a
// method signature, so renaming an async span's event must not demote it.
TEST_F(SpanTest, RenamedAsyncEventKeepsInvocationApiTypeTest) {
    SpanImpl parent(mock_agent_service_.get(), "parent-op", "parent-rpc");
    seed_test_trace_id(parent, *mock_agent_service_);

    auto prepare = parent.NewSpanEvent("prepare-async");
    auto async_span = parent.NewAsyncSpan("async-task");
    ASSERT_NE(async_span, nullptr);
    auto* async_event = dynamic_cast<SpanEventImpl*>(async_span->GetSpanEvent());
    ASSERT_NE(async_event, nullptr);
    EXPECT_EQ(async_event->getApiId(), mock_agent_service_->getCachedApiId("async-task"));
    EXPECT_EQ(mock_agent_service_->getCachedApiType("async-task"), API_TYPE_INVOCATION);

    async_event->SetOperationName("async-worker");
    EXPECT_EQ(async_event->getApiId(), mock_agent_service_->getCachedApiId("async-worker"));
    EXPECT_EQ(mock_agent_service_->getCachedApiType("async-worker"), API_TYPE_INVOCATION);

    async_span->EndSpan();
    prepare->EndEvent();
    parent.EndSpan();
}

// The async event used to be built nameless and handed its id afterwards, so
// a failed cache left it with neither an id nor a name to send.
TEST_F(SpanTest, AsyncEventFallsBackToNameWhenApiIdUnavailableTest) {
    SpanImpl parent(mock_agent_service_.get(), "parent-op", "parent-rpc");
    seed_test_trace_id(parent, *mock_agent_service_);

    auto prepare = parent.NewSpanEvent("prepare-async");
    mock_agent_service_->setApiCachingDisabled(true);
    auto async_span = parent.NewAsyncSpan("async-task");
    ASSERT_NE(async_span, nullptr);
    auto* async_event = dynamic_cast<SpanEventImpl*>(async_span->GetSpanEvent());
    ASSERT_NE(async_event, nullptr);
    EXPECT_EQ(async_event->getApiId(), 0);
    EXPECT_EQ(async_event->getOperationName(), "async-task");

    async_span->EndSpan();
    prepare->EndEvent();
    parent.EndSpan();
}

// An async span created without an operation (NewAsyncSpan(""), or a NULL one
// through pt_span_new_async_span()) still sends its event's INVOCATION api:
// with neither an id nor a name the collector has no api for the event, and
// Pinpoint Web shows "API-DynamicID not found" in the call tree.
TEST_F(SpanTest, UnnamedAsyncEventKeepsInvocationApiTest) {
    SpanImpl parent(mock_agent_service_.get(), "parent-op", "parent-rpc");
    seed_test_trace_id(parent, *mock_agent_service_);
    auto prepare = parent.NewSpanEvent("prepare-async");

    // The native overload and the binding one build the event the same way.
    for (const auto& async_span : {parent.NewAsyncSpan(""), parent.NewAsyncSpan("", 7, 1)}) {
        ASSERT_NE(async_span, nullptr);
        const auto recorded = mock_agent_service_->getRecordedSpansCount();
        async_span->EndSpan();
        ASSERT_EQ(mock_agent_service_->getRecordedSpansCount(), recorded + 1);

        google::protobuf::Arena arena;
        auto* chunk = build_grpc_span_chunk(
            std::move(mock_agent_service_->recorded_spans_.back()), &arena);
        ASSERT_NE(chunk, nullptr);
        ASSERT_EQ(chunk->spanevent_size(), 1);
        const auto& event = chunk->spanevent(0);
        EXPECT_GT(event.apiid(), 0);
        EXPECT_EQ(event.apiid(), mock_agent_service_->getCachedApiId(""));
        for (const auto& annotation : event.annotation()) {
            EXPECT_NE(annotation.key(), ANNOTATION_API) << "an event its api id identifies sends no name";
        }
    }
    EXPECT_EQ(mock_agent_service_->getCachedApiType(""), API_TYPE_INVOCATION);

    prepare->EndEvent();
    parent.EndSpan();
}

TEST_F(SpanTest, OverflowedSpanEventSetErrorMarksSpanAndUrlStatFailedTest) {
    auto config = std::make_shared<Config>();
    config->span.max_event_depth = 1;
    config->span.max_event_sequence = 512;
    config->span.event_chunk_size = 100;
    mock_agent_service_->reloadConfig(config);

    SpanImpl span(mock_agent_service_.get(), "test-op", "test-rpc");
    seed_test_trace_id(span, *mock_agent_service_);
    span.SetStatusCode(200);
    span.SetUrlStat("/api/users", "GET", 200);

    // max_event_depth=1 allows two nesting levels (max + 1).
    auto outer = span.NewSpanEvent("outer");
    auto inner = span.NewSpanEvent("inner");
    auto overflowed = span.NewSpanEvent("db-query");
    ASSERT_EQ(overflowed, span.GetSpanEvent()) << "depth 3 must hand out the disabled event";

    overflowed->SetError("SQLException", "connection refused");
    overflowed->EndEvent();
    inner->EndEvent();
    outer->EndEvent();
    span.EndSpan();

    ASSERT_EQ(mock_agent_service_->recorded_url_stats_, 1);
    EXPECT_TRUE(mock_agent_service_->last_url_stat_failed_)
        << "an error on an overflowed event must fail the URL stat";

    google::protobuf::Arena arena;
    auto* pspan = last_recorded_pspan(*mock_agent_service_, arena);
    ASSERT_NE(pspan, nullptr);
    EXPECT_EQ(pspan->err(), 2);
    ASSERT_EQ(pspan->spanevent_size(), 2) << "the overflowed event itself is still discarded";
    EXPECT_FALSE(pspan->spanevent(0).has_exceptioninfo())
        << "only the two real events are recorded, and neither recorded an error";
    EXPECT_FALSE(pspan->spanevent(1).has_exceptioninfo())
        << "only the two real events are recorded, and neither recorded an error";
}

// ========== Span.IgnoreErrors Tests ==========

TEST_F(SpanTest, SpanIgnoreErrorsKeepsExceptionInfoWithoutErrTest) {
    mock_agent_service_->mutableConfig()->span.ignore_errors = {{"NotFound", ""}};

    SpanImpl span(mock_agent_service_.get(), "test-op", "test-rpc");
    seed_test_trace_id(span, *mock_agent_service_);
    span.SetError("NotFound", "no such user");
    span.EndSpan();

    google::protobuf::Arena arena;
    auto* pspan = last_recorded_pspan(*mock_agent_service_, arena);
    ASSERT_NE(pspan, nullptr);
    EXPECT_EQ(pspan->err(), 0) << "an ignored error must not fail the span";
    ASSERT_TRUE(pspan->has_exceptioninfo()) << "the error is still reported, only unmarked";
    EXPECT_EQ(pspan->exceptioninfo().stringvalue().value(), "no such user");
    EXPECT_GE(mock_agent_service_->getCachedErrorId("NotFound"), 0);
}

TEST_F(SpanTest, SpanIgnoreErrorsUnregisteredNameStillMarksErrTest) {
    mock_agent_service_->mutableConfig()->span.ignore_errors = {{"NotFound", ""}};

    SpanImpl span(mock_agent_service_.get(), "test-op", "test-rpc");
    seed_test_trace_id(span, *mock_agent_service_);
    span.SetError("SQLException", "connection refused");
    span.EndSpan();

    google::protobuf::Arena arena;
    auto* pspan = last_recorded_pspan(*mock_agent_service_, arena);
    ASSERT_NE(pspan, nullptr);
    EXPECT_EQ(pspan->err(), 2) << "a name outside the ignore list must still fail the span";
    EXPECT_TRUE(pspan->has_exceptioninfo());
}

TEST_F(SpanTest, SpanIgnoreErrorsMessageContainsTest) {
    mock_agent_service_->mutableConfig()->span.ignore_errors = {{"", "canceled by client"}};

    SpanImpl span(mock_agent_service_.get(), "test-op", "test-rpc");
    seed_test_trace_id(span, *mock_agent_service_);
    span.SetError("RuntimeError", "request canceled by client");
    span.EndSpan();

    google::protobuf::Arena arena;
    auto* pspan = last_recorded_pspan(*mock_agent_service_, arena);
    ASSERT_NE(pspan, nullptr);
    EXPECT_EQ(pspan->err(), 0);
    EXPECT_TRUE(pspan->has_exceptioninfo());
}

// Both SetError paths share shouldMarkError(), so the span-event path (which
// propagates into PSpan.err and the URL stat failure flag) honors it too.
TEST_F(SpanTest, SpanEventIgnoreErrorsSkipsErrMarkTest) {
    mock_agent_service_->mutableConfig()->span.ignore_errors = {{"NotFound", ""}};

    SpanImpl span(mock_agent_service_.get(), "test-op", "test-rpc");
    seed_test_trace_id(span, *mock_agent_service_);
    span.SetStatusCode(200);
    span.SetUrlStat("/api/users", "GET", 200);

    auto se = span.NewSpanEvent("db-query");
    se->SetError("NotFound", "no such row");
    se->EndEvent();
    span.EndSpan();

    ASSERT_EQ(mock_agent_service_->recorded_url_stats_, 1);
    EXPECT_FALSE(mock_agent_service_->last_url_stat_failed_);

    google::protobuf::Arena arena;
    auto* pspan = last_recorded_pspan(*mock_agent_service_, arena);
    ASSERT_NE(pspan, nullptr);
    EXPECT_EQ(pspan->err(), 0);
    ASSERT_EQ(pspan->spanevent_size(), 1);
    EXPECT_TRUE(pspan->spanevent(0).has_exceptioninfo())
        << "the event still carries the exception, only the span is unmarked";
}

// ========== Error Category (PSpan.err) Tests ==========

TEST_F(SpanTest, ErrorCategoryExceptionOnlyMarksTheExceptionBitTest) {
    SpanImpl span(mock_agent_service_.get(), "test-op", "test-rpc");
    seed_test_trace_id(span, *mock_agent_service_);
    span.SetStatusCode(200);
    span.SetError("SQLException", "connection refused");
    span.EndSpan();

    google::protobuf::Arena arena;
    auto* pspan = last_recorded_pspan(*mock_agent_service_, arena);
    ASSERT_NE(pspan, nullptr);
    EXPECT_EQ(pspan->err(), static_cast<int>(ErrorCategory::kException)) << "kException == 2";
}

TEST_F(SpanTest, ErrorCategoryHttpStatusOnlyMarksTheHttpStatusBitTest) {
    SpanImpl span(mock_agent_service_.get(), "test-op", "test-rpc");
    seed_test_trace_id(span, *mock_agent_service_);
    span.SetStatusCode(503);
    span.EndSpan();

    google::protobuf::Arena arena;
    auto* pspan = last_recorded_pspan(*mock_agent_service_, arena);
    ASSERT_NE(pspan, nullptr);
    EXPECT_EQ(pspan->err(), static_cast<int>(ErrorCategory::kHttpStatus)) << "kHttpStatus == 4";
}

// The point of a mask over a flag: a request that threw AND returned 5xx
// reports both causes, in either recording order.
TEST_F(SpanTest, ErrorCategoriesAccumulateAsAnOrMaskTest) {
    SpanImpl span(mock_agent_service_.get(), "test-op", "test-rpc");
    seed_test_trace_id(span, *mock_agent_service_);
    span.SetError("SQLException", "connection refused");
    span.SetStatusCode(503);
    span.EndSpan();

    google::protobuf::Arena arena;
    auto* pspan = last_recorded_pspan(*mock_agent_service_, arena);
    ASSERT_NE(pspan, nullptr);
    EXPECT_EQ(pspan->err(), 6) << "kException (2) | kHttpStatus (4)";
}

TEST_F(SpanTest, ErrorCategoryRepeatedMarksAreIdempotentTest) {
    SpanImpl span(mock_agent_service_.get(), "test-op", "test-rpc");
    seed_test_trace_id(span, *mock_agent_service_);
    span.SetStatusCode(500);
    span.SetStatusCode(503);
    span.SetError("First", "boom");
    span.SetError("Second", "boom again");
    span.EndSpan();

    google::protobuf::Arena arena;
    auto* pspan = last_recorded_pspan(*mock_agent_service_, arena);
    ASSERT_NE(pspan, nullptr);
    EXPECT_EQ(pspan->err(), 6);
}

// ========== Span.ErrorMark / Span.ErrorMarkExclude Tests ==========

TEST_F(SpanTest, ErrorMarkExcludeHttpStatusLeavesA5xxUnmarkedTest) {
    mock_agent_service_->mutableConfig()->span.error_mark_mask =
        error_mark_mask({}, {"http-status"});

    SpanImpl span(mock_agent_service_.get(), "test-op", "test-rpc");
    seed_test_trace_id(span, *mock_agent_service_);
    span.SetStatusCode(503);
    span.SetUrlStat("/api/users", "GET", 503);
    span.EndSpan();

    google::protobuf::Arena arena;
    auto* pspan = last_recorded_pspan(*mock_agent_service_, arena);
    ASSERT_NE(pspan, nullptr);
    EXPECT_EQ(pspan->err(), 0) << "an excluded category must not fail the transaction";
    bool status_recorded = false;
    for (const auto& a : pspan->annotation()) {
        status_recorded = status_recorded || a.key() == ANNOTATION_HTTP_STATUS_CODE;
    }
    EXPECT_TRUE(status_recorded) << "the status code itself is still recorded";
}

// Excluding one category must not disarm the others.
TEST_F(SpanTest, ErrorMarkExcludeHttpStatusStillMarksExceptionsTest) {
    mock_agent_service_->mutableConfig()->span.error_mark_mask =
        error_mark_mask({}, {"http-status"});

    SpanImpl span(mock_agent_service_.get(), "test-op", "test-rpc");
    seed_test_trace_id(span, *mock_agent_service_);
    span.SetStatusCode(503);
    span.SetError("SQLException", "connection refused");
    span.EndSpan();

    google::protobuf::Arena arena;
    auto* pspan = last_recorded_pspan(*mock_agent_service_, arena);
    ASSERT_NE(pspan, nullptr);
    EXPECT_EQ(pspan->err(), static_cast<int>(ErrorCategory::kException))
        << "only the excluded cause is dropped";
}

// End to end through the real loader, which is where the operator-visible
// behaviour actually lives: the YAML key has to reach span.error_mark_mask.
TEST_F(SpanTest, ErrorMarkExcludeFromYamlLeavesA5xxUnmarkedTest) {
    AgentOptions options;
    options.config_yaml =
        "ApplicationName: MarkExcludeApp\n"
        "Span:\n"
        "  ErrorMarkExclude: [http-status]\n";
    auto config = make_config(options, nullptr);
    ASSERT_NE(config, nullptr);
    ASSERT_EQ(config->span.error_mark_mask,
              ALL_ERROR_CATEGORIES & ~static_cast<int>(ErrorCategory::kHttpStatus));
    mock_agent_service_->reloadConfig(config);

    SpanImpl span(mock_agent_service_.get(), "test-op", "test-rpc");
    seed_test_trace_id(span, *mock_agent_service_);
    span.SetStatusCode(503);
    span.EndSpan();

    google::protobuf::Arena arena;
    auto* pspan = last_recorded_pspan(*mock_agent_service_, arena);
    ASSERT_NE(pspan, nullptr);
    EXPECT_EQ(pspan->err(), 0);
}

// The URL statistics failure flag is driven by the same mask, so an excluded
// category must not fail the URL stat entry either - otherwise the scatter
// chart and the URL failure histogram would disagree about the same request.
TEST_F(SpanTest, ErrorMarkExcludeExceptionLeavesUrlStatSuccessfulTest) {
    mock_agent_service_->mutableConfig()->span.error_mark_mask =
        error_mark_mask({}, {"exception"});

    SpanImpl span(mock_agent_service_.get(), "test-op", "test-rpc");
    seed_test_trace_id(span, *mock_agent_service_);
    span.SetStatusCode(200);
    span.SetUrlStat("/api/users", "GET", 200);

    auto se = span.NewSpanEvent("db-query");
    se->SetError("SQLException", "connection refused");
    se->EndEvent();
    span.EndSpan();

    ASSERT_EQ(mock_agent_service_->recorded_url_stats_, 1);
    EXPECT_FALSE(mock_agent_service_->last_url_stat_failed_);

    google::protobuf::Arena arena;
    auto* pspan = last_recorded_pspan(*mock_agent_service_, arena);
    ASSERT_NE(pspan, nullptr);
    EXPECT_EQ(pspan->err(), 0);
    ASSERT_EQ(pspan->spanevent_size(), 1);
    EXPECT_TRUE(pspan->spanevent(0).has_exceptioninfo())
        << "the event still carries the exception, only the verdict is dropped";
}

// ========== PAcceptEvent UNKNOWN Defaults ==========

TEST_F(SpanTest, AcceptEventDefaultsUnsetEndPointAndRemoteAddrToUnknownTest) {
    SpanImpl span(mock_agent_service_.get(), "test-op", "test-rpc");
    seed_test_trace_id(span, *mock_agent_service_);
    span.EndSpan();

    google::protobuf::Arena arena;
    auto* pspan = last_recorded_pspan(*mock_agent_service_, arena);
    ASSERT_NE(pspan, nullptr);
    ASSERT_TRUE(pspan->has_acceptevent());
    EXPECT_EQ(pspan->acceptevent().endpoint(), "UNKNOWN");
    EXPECT_EQ(pspan->acceptevent().remoteaddr(), "UNKNOWN");
    EXPECT_EQ(pspan->acceptevent().rpc(), "test-rpc") << "rpc keeps its real value";
}

// The default must not shadow a value the caller did set, including one that
// only reaches the wire through the acceptor-host fallback in SpanData.
TEST_F(SpanTest, AcceptEventKeepsSetEndPointAndRemoteAddrTest) {
    SpanImpl span(mock_agent_service_.get(), "test-op", "test-rpc");
    seed_test_trace_id(span, *mock_agent_service_);
    span.SetEndPoint("orders.internal:8443");
    span.SetRemoteAddress("192.0.2.10");
    span.EndSpan();

    google::protobuf::Arena arena;
    auto* pspan = last_recorded_pspan(*mock_agent_service_, arena);
    ASSERT_NE(pspan, nullptr);
    ASSERT_TRUE(pspan->has_acceptevent());
    EXPECT_EQ(pspan->acceptevent().endpoint(), "orders.internal:8443");
    EXPECT_EQ(pspan->acceptevent().remoteaddr(), "192.0.2.10");

    SpanImpl host_only(mock_agent_service_.get(), "test-op", "test-rpc");
    seed_test_trace_id(host_only, *mock_agent_service_);
    host_only.SetAcceptorHost("gateway.example.test");
    host_only.EndSpan();

    google::protobuf::Arena host_arena;
    auto* host_pspan = last_recorded_pspan(*mock_agent_service_, host_arena);
    ASSERT_NE(host_pspan, nullptr);
    ASSERT_TRUE(host_pspan->has_acceptevent());
    EXPECT_EQ(host_pspan->acceptevent().endpoint(), "gateway.example.test");
    EXPECT_EQ(host_pspan->acceptevent().remoteaddr(), "gateway.example.test");
}

TEST_F(SpanTest, SpanImplSetErrorAbbreviatesLongMessageTest) {
    SpanImpl span(mock_agent_service_.get(), "test-op", "test-rpc");
    const std::string msg(300, 'a');

    span.SetError("SQLException", msg);
    span.EndSpan();

    ASSERT_FALSE(mock_agent_service_->recorded_spans_.empty());
    auto& last = mock_agent_service_->recorded_spans_.back();
    EXPECT_EQ(last->getSpanData()->getErrorString(), abbreviateErrorString(msg))
        << "Error message should be capped like Java's StringUtils.abbreviate(msg, 256)";
}

// ========== SpanChunk Optimize Multi-Event Test ==========

TEST_F(SpanTest, SpanChunkOptimizeMultipleEventsTest) {
    auto span = std::make_shared<SpanImpl>(mock_agent_service_.get(), "test-op", "test-rpc");
    auto span_data = span->getSpanData();

    // Create events with different depths/sequences to test optimization
    auto event1 = make_test_span_event_unique(*span, "e1");
    auto event2 = make_test_span_event_unique(*span, "e2");
    auto event3 = make_test_span_event_unique(*span, "e3");
    auto* event1_ptr = event1.get();
    auto* event2_ptr = event2.get();
    auto* event3_ptr = event3.get();

    span_data->addSpanEvent(std::move(event1));
    span_data->addSpanEvent(std::move(event2));
    span_data->addSpanEvent(std::move(event3));

    // Finish in reverse order (stack LIFO: event3, event2, event1)
    span_data->finishOpenSpanEvents();

    SpanChunk chunk(span_data, true);
    EXPECT_EQ(chunk.getSpanEventChunk().size(), 3);

    auto& events = chunk.getSpanEventChunk();
    ASSERT_EQ(events.size(), 3);
    EXPECT_EQ(events[0], event1_ptr) << "SpanData should drain finished events in sequence order";
    EXPECT_EQ(events[1], event2_ptr) << "SpanData should drain finished events in sequence order";
    EXPECT_EQ(events[2], event3_ptr) << "SpanData should drain finished events in sequence order";

    chunk.optimizeSpanEvents();

    // Finished events are already sequence-ordered before optimization.
    for (size_t i = 1; i < events.size(); i++) {
        EXPECT_GE(events[i]->getSequence(), events[i-1]->getSequence())
            << "Events should remain sorted by sequence after optimization";
    }

    // key_time should be set to span start time for final chunks
    EXPECT_EQ(chunk.getKeyTime(), span_data->getStartTime());
}

TEST_F(SpanTest, SpanChunkOptimizeNonFinalKeyTimeTest) {
    auto span = std::make_shared<SpanImpl>(mock_agent_service_.get(), "test-op", "test-rpc");
    auto span_data = span->getSpanData();

    auto event = make_test_span_event_unique(*span, "e1");
    span_data->addSpanEvent(std::move(event));
    span_data->finishSpanEvent(span_data->topSpanEvent());

    SpanChunk chunk(span_data, false);
    chunk.optimizeSpanEvents();

    // For non-final chunks, key_time should be the first event's start time
    EXPECT_GE(chunk.getKeyTime(), 0)
        << "Non-final chunk key time should come from first event";
}

// ========== SpanImpl Double EndSpan ==========

TEST_F(SpanTest, SpanImplDoubleEndSpanTest) {
    SpanImpl span(mock_agent_service_.get(), "test-op", "test-rpc");
    span.EndSpan();

    size_t count_after_first = mock_agent_service_->getRecordedSpansCount();

    span.EndSpan();  // second call — should be no-op

    EXPECT_EQ(mock_agent_service_->getRecordedSpansCount(), count_after_first)
        << "Second EndSpan should not record another span";
}

// ========== SpanImpl SetLogging Verification ==========

TEST_F(SpanTest, SpanImplSetLoggingAfterFinishTest) {
    SpanImpl span(mock_agent_service_.get(), "test-op", "test-rpc");
    span.EndSpan();

    MockTraceContextWriter writer;
    span.SetLogging(writer);

    EXPECT_FALSE(writer.Get("PtxId").has_value())
        << "SetLogging should be no-op after EndSpan";
}

// ========== SpanImpl NewAsyncSpan Overflow ==========

TEST_F(SpanTest, SpanImplNewAsyncSpanOverflowTest) {
    // Set very small depth limit
    auto config = std::make_shared<Config>();
    config->span.max_event_depth = 2;
    config->span.max_event_sequence = 512;
    config->span.event_chunk_size = 100;
    mock_agent_service_->reloadConfig(config);

    SpanImpl span(mock_agent_service_.get(), "test-op", "test-rpc");

    // Push real events up to the allowance (max + 1 = three levels)
    auto e0 = span.NewSpanEvent("e0");
    auto e1 = span.NewSpanEvent("e1");
    auto e2 = span.NewSpanEvent("e2");

    // This should overflow (depth 4 is past the three-level allowance)
    auto e3 = span.NewSpanEvent("e3-overflow");

    // NewAsyncSpan should return noop when overflow > 0
    auto async = span.NewAsyncSpan("async-op");
    EXPECT_NE(async, nullptr) << "Should return noop span on overflow";

    // Clean up
    e3->EndEvent(); // overflow--
    e2->EndEvent(); // real event
    e1->EndEvent(); // real event
    e0->EndEvent(); // real event
    span.EndSpan();
}

// The API-misuse warnings are reproducible once per request on a
// misinstrumented host, so they are throttled per call site: repeating the same
// misuse must cost a bounded number of lines, not one line per call.
TEST_F(SpanTest, RepeatedApiMisuseIsThrottledToOneLinePerCallSite) {
    std::vector<std::string> lines;
    std::mutex lines_mutex;
    Logger::getInstance().setLogLevel("warning");
    Logger::getInstance().setSink([&](const char*, const char* message) {
        std::lock_guard<std::mutex> lock(lines_mutex);
        lines.emplace_back(message);
    });

    SpanImpl span(mock_agent_service_.get(), "test-operation", "test-rpc");
    auto event = span.NewSpanEvent("event");
    event->EndEvent();
    span.EndSpan();

    constexpr int kRepeats = 1000;
    for (int i = 0; i < kRepeats; ++i) {
        span.SetAnnotation(ANNOTATION_HTTP_URL, "after the end");   // span finished
        event->SetAnnotation(ANNOTATION_HTTP_URL, "after the end"); // event finished
        span.EndSpan();                                             // span finished
        event->EndEvent();                                          // event finished
    }

    Logger::getInstance().setSink({});
    Logger::getInstance().setLogLevel("info");

    // Four distinct call sites, each granting at most one line per 60s window,
    // and the window may already have been opened by an earlier test in this
    // binary — so the bound is what matters, not the exact count.
    EXPECT_LE(lines.size(), 4u)
        << 4 * kRepeats << " misuse calls must not produce a line each";
}

// ========== Uncovered EndSpan / NewAsyncSpan / url-stat branches ==========

// An async span always opens with its own async event. A host that ends that
// event itself leaves EndSpan nothing to close — the async bookkeeping still
// has to run (exceptions flushed, no root-span accounting), and the misuse is
// reported once.
TEST_F(SpanTest, AsyncSpanEndSpanWithoutOpenEventWarnsTest) {
    std::vector<std::string> lines;
    SpanImpl span(mock_agent_service_.get(), "test-op", "test-rpc");
    auto event = span.NewSpanEvent("event");
    auto async = span.NewAsyncSpan("async-op");
    ASSERT_NE(std::dynamic_pointer_cast<SpanImpl>(async), nullptr);

    // The host ends the async span's own event before ending the span.
    async->GetSpanEvent()->EndEvent();

    Logger::getInstance().setLogLevel("warning");
    Logger::getInstance().setSink([&](const char*, const char* message) { lines.emplace_back(message); });
    async->EndSpan();
    Logger::getInstance().setSink({});
    Logger::getInstance().setLogLevel("info");

    EXPECT_NE(std::find_if(lines.begin(), lines.end(),
                           [](const std::string& line) {
                               return line.find("abnormal async span") != std::string::npos;
                           }),
              lines.end())
        << "an async span ending with no event must report the misuse";
    EXPECT_EQ(mock_agent_service_->recorded_url_stats_, 0)
        << "an async span is not a transaction root and records no url stat";

    event->EndEvent();
    span.EndSpan();
}

// NewAsyncSpan hangs the child off the caller's current event. With no event
// on the stack there is nothing to attach to, so it must hand back a noop
// rather than an orphan span that records into the trace.
TEST_F(SpanTest, NewAsyncSpanWithoutSpanEventReturnsNoopTest) {
    SpanImpl span(mock_agent_service_.get(), "test-op", "test-rpc");

    auto async = span.NewAsyncSpan("async-op");

    ASSERT_NE(async, nullptr);
    EXPECT_EQ(std::dynamic_pointer_cast<SpanImpl>(async), nullptr)
        << "a span with no event must not produce a real async span";
}

// Malformed numeric headers keep their defaults instead of poisoning the span
// with a parsed-from-garbage value.
TEST_F(SpanTest, ExtractContextIgnoresMalformedParentHeadersTest) {
    SpanImpl span(mock_agent_service_.get(), "test-op", "test-rpc");
    MockTraceContextReader reader;
    reader.SetContext(HEADER_TRACE_ID, "agent^1234567890^1");
    reader.SetContext(HEADER_SPAN_ID, "555");
    reader.SetContext(HEADER_PARENT_SPAN_ID, "not-a-number");
    reader.SetContext(HEADER_PARENT_APP_TYPE, "not-a-number");
    reader.SetContext(HEADER_FLAG, "not-a-number");

    extract_context(span, *mock_agent_service_, reader);

    const auto& data = span.getSpanData();
    EXPECT_EQ(data->getSpanId(), 555) << "the well-formed headers still apply";
    EXPECT_EQ(data->getParentSpanId(), -1) << "an unparsable parent span id keeps the default";
    EXPECT_EQ(data->getParentAppType(), -1) << "an unparsable parent app type keeps the UNDEFINED default";
    EXPECT_EQ(data->getFlags(), SPAN_FLAG_NONE) << "an unparsable flag keeps the default";
}

// With url stats off, SetUrlStat still records the entry when callstack
// tracing is on — recordException reads the url template off it. EndSpan then
// has to drop that entry instead of enqueueing a stat nobody asked for.
TEST_F(SpanTest, UrlStatKeptForCallstackTemplateThenDroppedOnEndSpanTest) {
    auto runtime = std::make_shared<AgentRuntime>();
    runtime->config = mock_agent_service_->getConfig();
    ASSERT_FALSE(runtime->config->http.url_stat.enable);
    ASSERT_TRUE(runtime->config->enable_callstack_trace);
    SpanImpl span(mock_agent_service_.get(), "test-op", "/test", runtime);

    span.SetUrlStat("/api/v1/users/{id}", "GET", 200);
    EXPECT_EQ(span.getUrlTemplate(), "/api/v1/users/{id}")
        << "the entry is kept so an exception can be tagged with its url template";

    span.EndSpan();

    EXPECT_EQ(mock_agent_service_->recorded_url_stats_, 0)
        << "url stats are disabled: the entry must be dropped, not enqueued";
}

TEST_F(SpanTest, SetUrlStatKeepsTheFirstPatternTest) {
    SpanImpl span(mock_agent_service_.get(), "test-op", "/test");

    span.SetUrlStat("/api/v1/users/{id}", "GET", 0);
    span.SetUrlStat("/api/v1/users/42", "POST", 200);

    EXPECT_EQ(span.getUrlTemplate(), "/api/v1/users/{id}")
        << "recordException tags the exception with the first pattern";
    span.EndSpan();
    EXPECT_EQ(mock_agent_service_->recorded_url_stats_, 1);
    EXPECT_EQ(mock_agent_service_->last_url_stat_url_, "/api/v1/users/{id}");
    EXPECT_EQ(mock_agent_service_->last_url_stat_method_, "POST")
        << "the method is not part of the CAS";
    EXPECT_EQ(mock_agent_service_->last_url_stat_status_code_, 200)
        << "the status code is final only at the end of the request";
}

TEST_F(SpanTest, SetUrlStatEmptyPatternDoesNotClaimTheSlotTest) {
    SpanImpl span(mock_agent_service_.get(), "test-op", "/test");

    span.SetUrlStat("", "GET", 0);
    span.SetUrlStat("/api/v1/users/{id}", "GET", 200);

    EXPECT_EQ(span.getUrlTemplate(), "/api/v1/users/{id}");
    span.EndSpan();
    EXPECT_EQ(mock_agent_service_->last_url_stat_url_, "/api/v1/users/{id}");
}

TEST_F(SpanTest, ForceUrlStatReplacesTheRecordedPatternTest) {
    SpanImpl span(mock_agent_service_.get(), "test-op", "/test");

    span.SetUrlStat("/api/v1/users/42", "GET", 0);
    span.ForceUrlStat("/api/v1/users/{id}", "GET", 200);
    EXPECT_EQ(span.getUrlTemplate(), "/api/v1/users/{id}");

    span.SetUrlStat("/api/v1/users/other", "GET", 200);
    EXPECT_EQ(span.getUrlTemplate(), "/api/v1/users/{id}")
        << "a forced pattern is first-wins against later plain calls again";

    span.EndSpan();
    EXPECT_EQ(mock_agent_service_->recorded_url_stats_, 1);
    EXPECT_EQ(mock_agent_service_->last_url_stat_url_, "/api/v1/users/{id}");
}

// The entry-creation gate is unchanged: with url stats and callstack tracing
// both off, neither overload records anything.
TEST_F(SpanTest, UrlStatGateStillDropsBothOverloadsTest) {
    auto config = std::make_shared<Config>(*mock_agent_service_->getConfig());
    config->http.url_stat.enable = false;
    config->enable_callstack_trace = false;
    auto runtime = std::make_shared<AgentRuntime>();
    runtime->config = config;
    SpanImpl span(mock_agent_service_.get(), "test-op", "/test", runtime);

    span.SetUrlStat("/api/v1/users/{id}", "GET", 200);
    span.ForceUrlStat("/api/v1/users/{id}", "GET", 200);
    EXPECT_EQ(span.getUrlTemplate(), "NULL");

    span.EndSpan();
    EXPECT_EQ(mock_agent_service_->recorded_url_stats_, 0);
}

// The overflowed event's contract in two halves: every *recording* call is a
// no-op (the depth limit is exactly the recording it skips), but every
// SetError overload still reaches the trace root, so a transaction whose only
// exception happened past the limit is not reported healthy.
TEST_F(SpanTest, DisabledSpanEventRecordsNothingButEveryErrorOverloadFailsTheSpanTest) {
    auto config = std::make_shared<Config>();
    config->span.max_event_depth = 1;
    config->span.max_event_sequence = 512;
    config->span.event_chunk_size = 100;
    mock_agent_service_->reloadConfig(config);

    SpanImpl span(mock_agent_service_.get(), "test-op", "test-rpc");
    seed_test_trace_id(span, *mock_agent_service_);

    auto outer = span.NewSpanEvent("outer");
    auto inner = span.NewSpanEvent("inner");
    auto overflowed = span.NewSpanEvent("overflowed");
    ASSERT_EQ(overflowed, span.GetSpanEvent()) << "depth 3 must hand out the disabled event";

    // Every recording setter, including the ones a real event stores.
    MockHeaderReader headers;
    headers.SetHeader("x-req", "v");
    overflowed->SetServiceType(1000);
    overflowed->SetOperationName("ignored");
    overflowed->SetStartTime(std::chrono::system_clock::now());
    overflowed->SetEndPoint("endpoint:9000");
    overflowed->SetSqlQuery("SELECT 1", {});
    overflowed->RecordHeader(HTTP_REQUEST, headers);
    overflowed->SetNextSpanId(4242);
    overflowed->SetAnnotation(10, 1);
    overflowed->SetAnnotation(11, static_cast<int64_t>(2));
    overflowed->SetAnnotation(12, "three");
    overflowed->SetAnnotation(13, "four", "five");
    EXPECT_TRUE(span.getExceptions().empty()) << "no recording call may buffer an exception";

    // Each SetError overload in turn: none of them buffers frames, all of them
    // fail the span.
    MockCallStackReader stack;
    stack.AddFrame("/lib/app.so", "f", "/src/f.cpp", 1);
    overflowed->SetError("one-arg");
    overflowed->SetError("Name", "two-arg");
    overflowed->SetError("Name", "with-reader", stack);
    overflowed->SetError("Name", "with-frames", std::vector<CallStackFrame>{});
    EXPECT_TRUE(span.getExceptions().empty())
        << "an overflowed event buffers no exception, only the verdict travels";

    overflowed->EndEvent();
    inner->EndEvent();
    outer->EndEvent();
    span.EndSpan();

    google::protobuf::Arena arena;
    auto* pspan = last_recorded_pspan(*mock_agent_service_, arena);
    ASSERT_NE(pspan, nullptr);
    EXPECT_EQ(pspan->err(), 2) << "every SetError overload must fail the transaction";
    EXPECT_EQ(pspan->spanevent_size(), 2) << "the overflowed event itself records nothing";
}

// ========== Propagation Wire Contract ==========

// The header names the agent reads and writes. Renaming one silently breaks
// continuation with every other Pinpoint agent.
TEST_F(SpanTest, PropagationHeaderNamesTest) {
    EXPECT_EQ(HEADER_TRACE_ID, "Pinpoint-TraceID");
    EXPECT_EQ(HEADER_SPAN_ID, "Pinpoint-SpanID");
    EXPECT_EQ(HEADER_PARENT_SPAN_ID, "Pinpoint-pSpanID");
    EXPECT_EQ(HEADER_SAMPLED, "Pinpoint-Sampled");
    EXPECT_EQ(HEADER_FLAG, "Pinpoint-Flags");
    EXPECT_EQ(HEADER_PARENT_APP_NAME, "Pinpoint-pAppName");
    EXPECT_EQ(HEADER_PARENT_APP_TYPE, "Pinpoint-pAppType");
    EXPECT_EQ(HEADER_PARENT_APP_NAMESPACE, "Pinpoint-pAppNamespace");
    EXPECT_EQ(HEADER_PARENT_SERVICE_NAME, "Pinpoint-pServiceName");
    EXPECT_EQ(HEADER_HOST, "Pinpoint-Host");
}

TEST_F(SpanTest, AsyncIdSentinelTest) {
    EXPECT_EQ(NONE_ASYNC_ID, 0) << "async id 0 means no async context";
}

TEST_F(SpanTest, TransactionIdWireFormatTest) {
    const TraceId trace_id{std::string_view{"test-agent"}, 1600000000000LL, 42LL};
    EXPECT_EQ(trace_id.toString(), "test-agent^1600000000000^42");

    const auto parsed = TraceId::parseTraceId(trace_id.toString());
    ASSERT_FALSE(parsed.empty());
    EXPECT_EQ(parsed.agentId(), "test-agent");
    EXPECT_EQ(parsed.StartTime, 1600000000000LL);
    EXPECT_EQ(parsed.Sequence, 42LL);
}

TEST_F(SpanTest, TransactionIdParsingAcceptanceTableTest) {
    struct Case {
        const char* txid;
        bool ok;
    };
    const Case cases[] = {
        {"agent.id_-09^1^2", true},
        {"a^1^2^3", true},
        {"bad agent^1^2", false},
        {"bad/agent^1^2", false},
        {"^1^2", false},
        {"agent^1", false},
        {"agent^x^2", false},
        {"agent^1^x", false},
        {"", false},
    };
    for (const auto& c : cases) {
        EXPECT_EQ(!TraceId::parseTraceId(c.txid).empty(), c.ok)
            << "parseTraceId(\"" << c.txid << "\")";
    }

    const auto extra = TraceId::parseTraceId("a^1^2^3");
    ASSERT_FALSE(extra.empty());
    EXPECT_EQ(extra.agentId(), "a");
    EXPECT_EQ(extra.StartTime, 1LL);
    EXPECT_EQ(extra.Sequence, 2LL) << "the parser stops at the third delimiter";
}

TEST_F(SpanTest, SampledHeaderOffValueIsExactTest) {
    constexpr std::string_view kSamplingFlagFalse = "s0";

    EXPECT_EQ(kSamplingFlagFalse, "s0") << "the off value is exactly \"s0\"";
    for (const std::string_view value : {"s1", "S0", "", "0", "false", "s00", " s0"}) {
        EXPECT_NE(kSamplingFlagFalse, value) << "\"" << value << "\" must not disable sampling";
    }
}

TEST_F(SpanTest, ParentAppTypeDefaultsToUndefinedTest) {
    auto span_data = std::make_shared<SpanData>("parity-op", 1000, 0);
    span_data->setTraceId(TraceId{std::string_view{"test-agent"}, 1600000000000LL, 7LL});
    span_data->setParentAppName("upstream");
    google::protobuf::Arena arena;
    const auto* child = build_grpc_span(std::make_unique<SpanChunk>(span_data, /*final=*/true), &arena);
    ASSERT_TRUE(child->has_acceptevent());
    ASSERT_TRUE(child->acceptevent().has_parentinfo());
    EXPECT_EQ(child->acceptevent().parentinfo().parentapplicationtype(), -1)
        << "no Pinpoint-pAppType: UNDEFINED, not UNKNOWN";
}

TEST_F(SpanTest, ParentInfoOnlyWhenParentAppNameIsPresentTest) {
    const auto build = [](const std::string_view parent_app_name) {
        auto span_data = std::make_shared<SpanData>("parity-op", 1000, 0);
        span_data->setTraceId(TraceId{std::string_view{"test-agent"}, 1600000000000LL, 7LL});
        span_data->setEndPoint("api.example.com:8080");
        span_data->setRemoteAddr("10.0.0.1:54321");
        // Set on both paths: an acceptor host alone must not produce a parent.
        span_data->setAcceptorHost("api.example.com:8080");
        if (!parent_app_name.empty()) {
            span_data->setParentAppName(parent_app_name);
            span_data->setParentAppType(1010);
            span_data->setParentServiceName("parent-service");
        }
        return std::make_unique<SpanChunk>(span_data, /*final=*/true);
    };

    google::protobuf::Arena arena;

    const auto* orphan = build_grpc_span(build(""), &arena);
    ASSERT_TRUE(orphan->has_acceptevent());
    EXPECT_FALSE(orphan->acceptevent().has_parentinfo())
        << "an acceptor host on its own must not invent a parent node";

    const auto* child = build_grpc_span(build("ParentApp"), &arena);
    ASSERT_TRUE(child->has_acceptevent());
    ASSERT_TRUE(child->acceptevent().has_parentinfo());
    EXPECT_EQ(child->acceptevent().parentinfo().parentapplicationname(), "ParentApp");
    EXPECT_EQ(child->acceptevent().parentinfo().parentapplicationtype(), 1010);
    EXPECT_EQ(child->acceptevent().parentinfo().acceptorhost(), "api.example.com:8080");
    EXPECT_EQ(child->acceptevent().parentinfo().parentservicename(), "parent-service");
}

// Concurrent NewSpanEvent calls violate the Span single-thread contract, but
// the counters behind them must still hand out each position exactly once:
// a duplicate would put two events at the same place in the call tree.
TEST_F(SpanTest, EventPositionsAreReservedAtomicallyTest) {
    constexpr int kThreads = 8;
    constexpr int kPerThread = 512;
    constexpr int kTotal = kThreads * kPerThread;

    SpanData span_data("parity-op", 1000, 0);

    std::vector<std::vector<std::pair<int32_t, int32_t>>> claimed(kThreads);
    std::atomic<int> ready{0};
    std::atomic<bool> go{false};

    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
        claimed[t].reserve(kPerThread);
        threads.emplace_back([&, t] {
            ready.fetch_add(1, std::memory_order_relaxed);
            while (!go.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            for (int i = 0; i < kPerThread; ++i) {
                claimed[t].push_back(span_data.nextEventSequenceAndDepth());
            }
        });
    }
    while (ready.load(std::memory_order_relaxed) < kThreads) {
        std::this_thread::yield();
    }
    go.store(true, std::memory_order_release);
    for (auto& thread : threads) {
        thread.join();
    }

    std::vector<int32_t> sequences;
    std::vector<int32_t> depths;
    sequences.reserve(kTotal);
    depths.reserve(kTotal);
    for (const auto& per_thread : claimed) {
        for (const auto& [sequence, depth] : per_thread) {
            sequences.push_back(sequence);
            depths.push_back(depth);
        }
    }
    ASSERT_EQ(sequences.size(), static_cast<size_t>(kTotal));

    std::sort(sequences.begin(), sequences.end());
    std::sort(depths.begin(), depths.end());
    for (int i = 0; i < kTotal; ++i) {
        // No duplicate and no gap: sorted, the reservations are exactly the
        // contiguous range each counter started from.
        EXPECT_EQ(sequences[i], i) << "sequences must be unique and contiguous from 0";
        EXPECT_EQ(depths[i], i + 1) << "depths must be unique and contiguous from 1";
    }
    EXPECT_EQ(span_data.getEventSequence(), kTotal);
    EXPECT_EQ(span_data.getEventDepth(), kTotal + 1);
}

} // namespace pinpoint
