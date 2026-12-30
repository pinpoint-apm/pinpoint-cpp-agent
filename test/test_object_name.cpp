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

#include "../src/object_name.h"
#include "../src/logging.h"
#include "../src/utility.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <vector>
#include <sys/wait.h>
#include <unistd.h>

namespace pinpoint {

namespace {

// Parse a canonical "8-4-4-4-12" UUID string into msb/lsb (big-endian layout).
Uuid uuid_from_string(const std::string& s) {
    std::string hex;
    hex.reserve(32);
    for (char c : s) {
        if (c != '-') {
            hex.push_back(c);
        }
    }
    EXPECT_EQ(hex.size(), 32u);
    Uuid uuid;
    uuid.msb = std::strtoull(hex.substr(0, 16).c_str(), nullptr, 16);
    uuid.lsb = std::strtoull(hex.substr(16, 16).c_str(), nullptr, 16);
    return uuid;
}

struct GoldenVector {
    const char* uuid;
    const char* base64;
};

const GoldenVector kGoldenVectors[] = {
    {"00000000-0000-0000-0000-000000000000", "AAAAAAAAAAAAAAAAAAAAAA"},
    {"ffffffff-ffff-ffff-ffff-ffffffffffff", "_____________________w"},
    {"12345678-90ab-cdef-1234-567890abcdef", "EjRWeJCrze8SNFZ4kKvN7w"},
    {"00112233-4455-6677-8899-aabbccddeeff", "ABEiM0RVZneImaq7zN3u_w"},
    {"0192f1a0-7e8b-7c3d-9f2e-1a2b3c4d5e6f", "AZLxoH6LfD2fLhorPE1ebw"},
    {"deadbeef-dead-beef-dead-beefdeadbeef", "3q2-796tvu_erb7v3q2-7w"},
};

} // namespace


TEST(Base64Uuid, EncodeMatchesGoldenVectors) {
    for (const auto& v : kGoldenVectors) {
        const Uuid uuid = uuid_from_string(v.uuid);
        const std::string encoded = base64_encode_uuid(uuid);
        EXPECT_EQ(encoded, v.base64) << "uuid=" << v.uuid;
        EXPECT_EQ(encoded.size(), 22u) << "uuid=" << v.uuid;
    }
}

TEST(Base64Uuid, DecodeRoundTripsGoldenVectors) {
    for (const auto& v : kGoldenVectors) {
        const auto decoded = base64_decode_uuid(v.base64);
        ASSERT_TRUE(decoded.has_value()) << "base64=" << v.base64;
        const Uuid expected = uuid_from_string(v.uuid);
        EXPECT_EQ(decoded->msb, expected.msb) << "uuid=" << v.uuid;
        EXPECT_EQ(decoded->lsb, expected.lsb) << "uuid=" << v.uuid;
    }
}

TEST(Base64Uuid, DecodeRejectsNonUuidInput) {
    EXPECT_FALSE(base64_decode_uuid("").has_value());
    EXPECT_FALSE(base64_decode_uuid("my-agent-id").has_value());       // wrong byte length
    EXPECT_FALSE(base64_decode_uuid("not base64 at all!").has_value()); // bad charset
    EXPECT_FALSE(base64_decode_uuid(std::string(24, 'A')).has_value()); // 18 bytes, not 16
}

TEST(Base64Uuid, UrlSafeAlphabetUsed) {
    // ffff... must use '_' (URL-safe) and never '+' or '/' or padding '='.
    const std::string all_ones = base64_encode_uuid(uuid_from_string(kGoldenVectors[1].uuid));
    EXPECT_NE(all_ones.find('_'), std::string::npos);
    EXPECT_EQ(all_ones.find('+'), std::string::npos);
    EXPECT_EQ(all_ones.find('/'), std::string::npos);
    EXPECT_EQ(all_ones.find('='), std::string::npos);

    // deadbeef... exercises both '-' and '_'.
    const std::string dead = base64_encode_uuid(uuid_from_string(kGoldenVectors[5].uuid));
    EXPECT_NE(dead.find('-'), std::string::npos);
    EXPECT_NE(dead.find('_'), std::string::npos);
}

// ---------------------------------------------------------------------------
// UUID v7 generation (RFC 9562)
// ---------------------------------------------------------------------------

TEST(UuidV7, VersionAndVariantBits) {
    for (int i = 0; i < 100; ++i) {
        const Uuid uuid = generate_uuid_v7();
        // version nibble (bits 12-15 of msb) must be 0x7.
        EXPECT_EQ((uuid.msb >> 12) & 0xF, 0x7u);
        // variant (top 2 bits of lsb) must be 0b10.
        EXPECT_EQ((uuid.lsb >> 62) & 0x3u, 0x2u);
    }
}

TEST(TraceIdV2, LeadsWithEpochMillisAndIsUnique) {
    const auto now_ms = [] {
        return static_cast<uint64_t>(to_milli_seconds(std::chrono::system_clock::now()));
    };
    std::set<std::string> seen;
    for (int i = 0; i < 1000; ++i) {
        const auto before = now_ms();
        const Uuid id = generate_trace_id_v2();
        EXPECT_GE(id.msb >> 16, before);
        EXPECT_LE(id.msb >> 16, now_ms());
        seen.insert(base64_encode_uuid(id));
    }
    EXPECT_EQ(seen.size(), 1000u);
}

// Forked siblings inherit this thread's generator state and can create an id in
// the same millisecond, so the random part alone must tell them apart.
TEST(TraceIdV2, ForkedSiblingsDiffer) {
    generate_trace_id_v2();  // seeds the generator before the forks
    const auto id_in_child = [] {
        int fds[2];
        EXPECT_EQ(pipe(fds), 0);
        const pid_t pid = fork();
        if (pid == 0) {
            const Uuid id = generate_trace_id_v2();
            _exit(write(fds[1], &id, sizeof(id)) == sizeof(id) ? 0 : 1);
        }
        Uuid id;
        EXPECT_EQ(read(fds[0], &id, sizeof(id)), static_cast<ssize_t>(sizeof(id)));
        waitpid(pid, nullptr, 0);
        close(fds[0]);
        close(fds[1]);
        return id;
    };
    EXPECT_NE(id_in_child().lsb, id_in_child().lsb);
}

TEST(UuidV7, EncodesTo22CharsAndIsUnique) {
    std::set<std::string> seen;
    for (int i = 0; i < 100; ++i) {
        const std::string b64 = base64_encode_uuid(generate_uuid_v7());
        EXPECT_EQ(b64.size(), 22u);
        seen.insert(b64);
    }
    EXPECT_EQ(seen.size(), 100u) << "generated agent ids should be unique";
}

// ---------------------------------------------------------------------------
// Version string parsing
// ---------------------------------------------------------------------------

TEST(NameVersionParse, KnownValuesCaseInsensitive) {
    EXPECT_EQ(parse_name_version("v1"), NameVersion::kV1);
    EXPECT_EQ(parse_name_version("V1"), NameVersion::kV1);
    EXPECT_EQ(parse_name_version("v3"), NameVersion::kV3);
    EXPECT_EQ(parse_name_version("V3"), NameVersion::kV3);
    EXPECT_EQ(parse_name_version("v4"), NameVersion::kV4);
    EXPECT_EQ(parse_name_version("V4"), NameVersion::kV4);
}

// Empty and unknown both resolve to v4, as the Java agent's
// NameVersion.getVersion() does (and its root config defaults to v4).
TEST(NameVersionParse, UnknownAndEmptyFallBackToV4) {
    EXPECT_EQ(parse_name_version(""), NameVersion::kV4);
    EXPECT_EQ(parse_name_version("v2"), NameVersion::kV4);
    EXPECT_EQ(parse_name_version("garbage"), NameVersion::kV4);
}

TEST(NameVersionParse, SurroundingWhitespaceIgnored) {
    EXPECT_EQ(parse_name_version(" v4 "), NameVersion::kV4);
    EXPECT_EQ(parse_name_version("\tv1\n"), NameVersion::kV1);
    EXPECT_EQ(parse_name_version("  "), NameVersion::kV4);
}

// Only an unknown value warns: empty is the documented default and "v3" is
// an explicit choice, so neither may fill the log on every (re)load.
TEST(NameVersionParse, UnknownValueLogsWarning) {
    std::vector<std::string> warnings;
    std::mutex warnings_mutex;
    Logger::getInstance().setSink([&](const char* level, const char* message) {
        std::lock_guard<std::mutex> lock(warnings_mutex);
        if (std::string_view(level) == "warning") {
            warnings.emplace_back(message);
        }
    });

    parse_name_version("");
    parse_name_version("v3");
    parse_name_version(" V4 ");
    parse_name_version("v5");
    Logger::getInstance().setSink({});

    std::lock_guard<std::mutex> lock(warnings_mutex);
    ASSERT_EQ(warnings.size(), 1u);
    EXPECT_NE(warnings[0].find("unknown uid version 'v5'"), std::string::npos) << warnings[0];
    EXPECT_NE(warnings[0].find("falling back to v4"), std::string::npos) << warnings[0];
}

// ---------------------------------------------------------------------------
// ID validation
// ---------------------------------------------------------------------------

TEST(ValidateId, CharsetAndLength) {
    EXPECT_TRUE(validate_id("abcABC123.-_", 24));
    EXPECT_FALSE(validate_id("", 24));                 // empty
    EXPECT_FALSE(validate_id("has space", 24));        // space not allowed
    EXPECT_FALSE(validate_id("slash/here", 24));       // '/' not allowed
    EXPECT_FALSE(validate_id("kor\xea\xb0\x80", 24));  // multibyte (non-ASCII) rejected
}

TEST(ValidateId, LengthBoundary) {
    EXPECT_TRUE(validate_id(std::string(24, 'a'), 24));
    EXPECT_FALSE(validate_id(std::string(25, 'a'), 24));
    EXPECT_TRUE(validate_id(std::string(254, 'a'), 254));
    EXPECT_FALSE(validate_id(std::string(255, 'a'), 254));
}

// ---------------------------------------------------------------------------
// resolve_object_name : v1 / v3 / v4
// ---------------------------------------------------------------------------

ObjectNameInput baseInput() {
    ObjectNameInput in;
    in.application_name = "test-app";
    return in;
}

// A valid input id is kept: this is how a config reload carries the running
// agent's (auto-generated) id through resolution instead of minting a new one.
TEST(ResolveV1V3, ProvidedAgentIdUsed) {
    ObjectNameInput in = baseInput();
    in.agent_id = "my-agent-id";
    const auto obj = resolve_object_name(NameVersion::kV3, in);
    ASSERT_TRUE(obj.has_value());
    EXPECT_EQ(obj->version, 1);
    EXPECT_EQ(obj->agent_id, "my-agent-id");
    EXPECT_EQ(obj->application_name, "test-app");
    EXPECT_FALSE(obj->is_v4());
}

TEST(ResolveV1V3, MissingAgentIdAutoGeneratedBase64) {
    const auto obj = resolve_object_name(NameVersion::kV3, baseInput());
    ASSERT_TRUE(obj.has_value());
    EXPECT_EQ(obj->agent_id.size(), 22u); // base64(UUID)
}

TEST(ResolveV1V3, AgentNameFallsBackToHostnamePid) {
    ObjectNameInput in = baseInput();
    in.agent_id = "agent-1";
    const auto obj = resolve_object_name(NameVersion::kV3, in);
    ASSERT_TRUE(obj.has_value());
    EXPECT_EQ(obj->agent_name, default_agent_name());
}

TEST(DefaultAgentName, IsValidHostnameDashPid) {
    const std::string name = default_agent_name();
    const std::string suffix = "-" + std::to_string(getpid());
    ASSERT_GT(name.size(), suffix.size());
    EXPECT_EQ(name.substr(name.size() - suffix.size()), suffix);
    EXPECT_TRUE(validate_id(name, object_name::AGENT_NAME_MAX_LEN_V4)) << name;
}

TEST(ResolveV1V3, MissingApplicationNameFails) {
    ObjectNameInput in;
    in.agent_id = "agent-1";
    EXPECT_FALSE(resolve_object_name(NameVersion::kV1, in).has_value());
    EXPECT_FALSE(resolve_object_name(NameVersion::kV3, in).has_value());
}

TEST(ResolveV1V3, ApplicationNameLengthLimitDiffers) {
    // 25-char application name: invalid for v1 (max 24), valid for v3 (max 254).
    ObjectNameInput in = baseInput();
    in.agent_id = "agent-1";
    in.application_name = std::string(25, 'a');

    EXPECT_FALSE(resolve_object_name(NameVersion::kV1, in).has_value());

    const auto v3 = resolve_object_name(NameVersion::kV3, in);
    ASSERT_TRUE(v3.has_value());
    EXPECT_EQ(v3->application_name, std::string(25, 'a'));

    // 255-char application name: invalid even for v3 (max 254).
    in.application_name = std::string(255, 'a');
    EXPECT_FALSE(resolve_object_name(NameVersion::kV3, in).has_value());
}

// The v4 serviceName lower bound is v4-only: v1/v3 carry no serviceName at
// all, so a short one must not keep them from resolving.
TEST(ResolveV1V3, ShortServiceNameIgnored) {
    ObjectNameInput in = baseInput();
    in.service_name = "ab";

    const auto obj = resolve_object_name(NameVersion::kV3, in);
    ASSERT_TRUE(obj.has_value());
    EXPECT_TRUE(obj->service_name.empty());
}

// Surrounding whitespace is trimmed before validation, as the Java agent's
// AgentProperties.getProperty does: `ServiceName: "svc "` must resolve to
// "svc", not fail the charset check and abort startup.
TEST(ResolveV1V3, SurroundingWhitespaceTrimmedBeforeValidation) {
    ObjectNameInput in;
    in.application_name = "  my-app\t";
    in.agent_name = " my-agent ";

    const auto obj = resolve_object_name(NameVersion::kV3, in);
    ASSERT_TRUE(obj.has_value());
    EXPECT_EQ(obj->application_name, "my-app");
    EXPECT_EQ(obj->agent_name, "my-agent");
}

TEST(ResolveV1V3, WhitespaceOnlyApplicationNameFails) {
    ObjectNameInput in;
    in.application_name = "   ";
    EXPECT_FALSE(resolve_object_name(NameVersion::kV3, in).has_value());
}

TEST(ResolveV4, SurroundingWhitespaceTrimmedBeforeValidation) {
    ObjectNameInput in;
    in.application_name = " test-app ";
    in.service_name = "\ttest-service\n";
    in.api_key = "  secret-key  ";
    in.agent_name = " my-agent ";

    const auto obj = resolve_object_name(NameVersion::kV4, in);
    ASSERT_TRUE(obj.has_value());
    EXPECT_EQ(obj->application_name, "test-app");
    EXPECT_EQ(obj->service_name, "test-service");
    EXPECT_EQ(obj->api_key, "secret-key");
    EXPECT_EQ(obj->agent_name, "my-agent");
}

// A whitespace-only api key is "no key" (Java: validateApiKey rejects the
// trimmed empty value), so it resolves empty and the apikey header is omitted.
TEST(ResolveV4, WhitespaceOnlyApiKeyResolvesEmpty) {
    ObjectNameInput in;
    in.application_name = "test-app";
    in.service_name = "test-service";
    in.api_key = "   ";

    const auto obj = resolve_object_name(NameVersion::kV4, in);
    ASSERT_TRUE(obj.has_value());
    EXPECT_TRUE(obj->api_key.empty());
}

TEST(ResolveV4, HappyPath) {
    ObjectNameInput in;
    in.application_name = "test-app";
    in.service_name = "test-service";
    in.api_key = "secret-key";
    in.agent_name = "my-agent";

    const auto obj = resolve_object_name(NameVersion::kV4, in);
    ASSERT_TRUE(obj.has_value());
    EXPECT_EQ(obj->version, 4);
    EXPECT_TRUE(obj->is_v4());
    EXPECT_EQ(obj->agent_id.size(), 22u);
    EXPECT_EQ(obj->agent_name, "my-agent");
    EXPECT_EQ(obj->service_name, "test-service");
    EXPECT_EQ(obj->api_key, "secret-key");
    // agent_id must be base64 of a generated UUID (i.e. decodable).
    EXPECT_TRUE(base64_decode_uuid(obj->agent_id).has_value());
}

// An input id that is not a base64-encoded UUID is regenerated: only the
// agent's own generated id (fed back on a config reload) can pass through.
TEST(ResolveV4, NonUuidAgentIdInputRegenerated) {
    ObjectNameInput in;
    in.agent_id = "user-supplied-id";
    in.application_name = "test-app";
    in.service_name = "test-service";
    in.api_key = "secret-key";

    const auto a = resolve_object_name(NameVersion::kV4, in);
    const auto b = resolve_object_name(NameVersion::kV4, in);
    ASSERT_TRUE(a.has_value());
    ASSERT_TRUE(b.has_value());
    EXPECT_NE(a->agent_id, "user-supplied-id");
    EXPECT_NE(a->agent_id, b->agent_id); // fresh UUID each resolve
}

// A decodable input id is kept: this is how a config reload carries the
// running agent's generated id through resolution instead of minting a new
// one. The kept id must stay a decodable base64 UUID.
TEST(ResolveV4, GeneratedAgentIdInputKeptOnReresolve) {
    ObjectNameInput in;
    in.application_name = "test-app";
    in.service_name = "test-service";
    in.api_key = "secret-key";

    const auto first = resolve_object_name(NameVersion::kV4, in);
    ASSERT_TRUE(first.has_value());

    in.agent_id = first->agent_id; // reload feeds the running id back in
    const auto again = resolve_object_name(NameVersion::kV4, in);
    ASSERT_TRUE(again.has_value());
    EXPECT_EQ(again->agent_id, first->agent_id);
    EXPECT_TRUE(base64_decode_uuid(again->agent_id).has_value());
}

TEST(ResolveV4, AgentNameDefaultsToHostnamePid) {
    ObjectNameInput in;
    in.application_name = "test-app";
    in.service_name = "test-service";
    in.api_key = "secret-key";
    // no agent_name provided

    const auto obj = resolve_object_name(NameVersion::kV4, in);
    ASSERT_TRUE(obj.has_value());
    EXPECT_EQ(obj->agent_name, default_agent_name());
}

TEST(ResolveV4, MissingServiceNameFails) {
    ObjectNameInput in;
    in.application_name = "test-app";
    in.api_key = "secret-key";

    EXPECT_FALSE(resolve_object_name(NameVersion::kV4, in).has_value());
}

TEST(ResolveV4, InvalidServiceNameFails) {
    ObjectNameInput in;
    in.application_name = "test-app";
    in.api_key = "secret-key";
    in.service_name = std::string(object_name::SERVICE_NAME_MAX_LEN + 1, 'a');
    EXPECT_FALSE(resolve_object_name(NameVersion::kV4, in).has_value());
}

// serviceName is the only id with a lower bound, as in the Java agent
// (IdValidatorV4.validateServiceName).
TEST(ResolveV4, ServiceNameMinLengthBoundary) {
    ObjectNameInput in;
    in.application_name = "test-app";
    in.api_key = "secret-key";

    in.service_name = std::string(object_name::SERVICE_NAME_MIN_LEN - 1, 'a');
    EXPECT_FALSE(resolve_object_name(NameVersion::kV4, in).has_value())
        << "a serviceName shorter than the minimum must abort resolution";

    in.service_name = std::string(object_name::SERVICE_NAME_MIN_LEN, 'a');
    const auto obj = resolve_object_name(NameVersion::kV4, in);
    ASSERT_TRUE(obj.has_value());
    EXPECT_EQ(obj->service_name, in.service_name);
}

// apiKey is optional for v4, as in the Java agent: resolution succeeds and
// the key stays empty so the gRPC metadata omits it.
TEST(ResolveV4, MissingApiKeyAllowed) {
    ObjectNameInput in;
    in.application_name = "test-app";
    in.service_name = "test-service";

    const auto obj = resolve_object_name(NameVersion::kV4, in);
    ASSERT_TRUE(obj.has_value());
    EXPECT_TRUE(obj->is_v4());
    EXPECT_EQ(obj->service_name, "test-service");
    EXPECT_TRUE(obj->api_key.empty());
}

TEST(ResolveV4, MissingApplicationNameFails) {
    ObjectNameInput in;
    in.service_name = "test-service";
    in.api_key = "secret-key";
    EXPECT_FALSE(resolve_object_name(NameVersion::kV4, in).has_value());
}

TEST(ResolveV4, ToStringMasksApiKey) {
    ObjectNameInput in;
    in.application_name = "test-app";
    in.service_name = "test-service";
    in.api_key = "super-secret-key";

    const auto obj = resolve_object_name(NameVersion::kV4, in);
    ASSERT_TRUE(obj.has_value());
    const std::string s = obj->to_string();
    EXPECT_EQ(s.find("super-secret-key"), std::string::npos);
    EXPECT_NE(s.find("****"), std::string::npos);
}

} // namespace pinpoint
