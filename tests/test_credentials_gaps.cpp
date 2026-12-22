// Fixture response shapes and helper modes the provider suites do not use, plus
// the null-argument contract of the C accessors.
#include "backends/aws_profile.hpp"
#include "backends/contract.hpp"
#include "backends/credentials.hpp"
#include "backends/s3_credentials.hpp"
#include "credential_cache.hpp"
#include "credential_support.hpp"
#include "karu/karu.h"
#include "test_support.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <latch>
#include <string>
#include <thread>

namespace karu::test {
namespace {

void null_accessors() {
    // The C API promises a defined answer for a null handle rather than a crash,
    // which is what a binding does while unwinding a failed constructor.
    EQ(karu_client_concurrency(nullptr), 0);
    EQ(karu_client_coalesce_gap(nullptr), std::uint64_t{0});
    EQ(karu_client_max_attempts(nullptr), 0);
    EQS(karu_locator_uri(nullptr), "");
    EQ(karu_locator_is_remote(nullptr), 0);
    EQ(karu_locator_window_offset(nullptr), std::uint64_t{0});
    EQ(karu_locator_window_length(nullptr), std::uint64_t{0});

    // Freeing a null handle is a no-op on every type.
    karu_config_free(nullptr);
    karu_client_free(nullptr);
    karu_locator_free(nullptr);
    karu_batch_free(nullptr);
    karu_free(nullptr);
}

void oauth_response_shapes() {
    // A 200 whose access_token is present but empty is not a credential.
    auto empty = backends::oauth_token("test token request", fixture_url("/oauth/empty-token"),
                                       "grant_type=none");
    OK(!empty.has_value());
    if (!empty) {
        EQ(empty.error().status, KARU_ERR_CREDENTIALS);
        OK(empty.error().message.find("no access_token") != std::string::npos);
    }

    // expires_in arrives quoted from some issuers, so the lifetime has to come
    // out of a JSON string as well as a JSON number.
    auto quoted = backends::oauth_token("test token request", fixture_url("/oauth/quoted-expiry"),
                                        "grant_type=none");
    OK(quoted.has_value());
    if (quoted) {
        EQS(quoted->bearer_token, "quoted-expiry-token");
        const std::int64_t now = static_cast<std::int64_t>(std::time(nullptr));
        OK(quoted->expires_at > now + 600);
        OK(quoted->expires_at <= now + 900);
    }
}

void oversized_credential_response() {
    // Credential replies are capped: a malicious or misconfigured endpoint must
    // not be able to make karu buffer an unbounded body.
    auto response = backends::credential_request("GET", fixture_url("/oversized"), {}, {});
    OK(!response.has_value());
    if (!response)
        EQ(response.error().status, KARU_ERR_CREDENTIALS);
}

void container_reply_without_secret() {
    // A container reply carrying only an access key is incomplete.
    ConfigBuilder builder(false);
    OK(builder
           .set("AWS_CONTAINER_CREDENTIALS_FULL_URI",
                fixture_url("/aws/container/key-only").c_str())
           .has_value());
    auto loaded = backends::load_aws_credentials(must_freeze(builder), "/vsis3/bucket/key");
    OK(!loaded.has_value());
    if (!loaded) {
        EQ(loaded.error().status, KARU_ERR_CREDENTIALS);
        OK(loaded.error().message.find("incomplete") != std::string::npos);
    }
}

void unterminated_sts_element() {
    // xml_value finds the opening tag and then runs off the end of the body.
    // A truncated response must read as incomplete, never as a partial success.
    TempTree tree("gaps-sts");
    const std::string token = tree.write("web-identity-token", "fixture-token\n");
    ConfigBuilder builder(false);
    OK(builder.set("AWS_ROLE_ARN", "arn:aws:iam::123456789012:role/karu").has_value());
    OK(builder.set("AWS_WEB_IDENTITY_TOKEN_FILE", token.c_str()).has_value());
    OK(builder.set("AWS_STS_ENDPOINT", fixture_url("/aws/sts/unterminated").c_str()).has_value());
    auto loaded = backends::load_aws_credentials(must_freeze(builder), "/vsis3/bucket/key");
    OK(!loaded.has_value());
    if (!loaded) {
        EQ(loaded.error().status, KARU_ERR_CREDENTIALS);
        OK(loaded.error().message.find("incomplete") != std::string::npos);
    }
}

void credential_process_without_access_key() {
    // The helper prints a secret and no key.
    TempTree tree("gaps-process");
    const std::string credentials = tree.write(
        "credentials",
        "[default]\ncredential_process = " + credential_process_command("no-key") + "\n");
    ConfigBuilder builder(false);
    OK(builder.set("AWS_SHARED_CREDENTIALS_FILE", credentials.c_str()).has_value());
    auto loaded = backends::load_aws_credentials(must_freeze(builder), "/vsis3/bucket/key");
    OK(!loaded.has_value());
    if (!loaded) {
        EQ(loaded.error().status, KARU_ERR_CREDENTIALS);
        OK(loaded.error().message.find("credential_process response is incomplete") !=
           std::string::npos);
    }
}

void ini_section_without_close() {
    // A line that opens a section and never closes it is a key/value line with
    // no separator, so it is skipped rather than treated as a section header.
    TempTree tree("gaps-ini");
    const std::string path = tree.write("config", "[unterminated\n"
                                                  "[default]\n"
                                                  "aws_access_key_id = AKIAINI\n"
                                                  "aws_secret_access_key = ini-secret\n");
    auto parsed = backends::read_ini(path, "gap config");
    OK(parsed.has_value());
    if (parsed) {
        EQ(parsed->count("unterminated"), std::size_t{0});
        EQ(parsed->count("default"), std::size_t{1});
        if (parsed->count("default") == 1)
            EQS(parsed->at("default").at("aws_access_key_id"), "AKIAINI");
    }
}

std::atomic<int> g_native_loads{0};

std::expected<ProviderCredentials, RequestError> counting_native_credentials(const ConfigSnapshot&,
                                                                             std::string_view) {
    const int load = g_native_loads.fetch_add(1, std::memory_order_relaxed) + 1;
    // Long enough for the failing siblings to arrive while the reload runs.
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    ProviderCredentials result;
    result.bearer_token = "native-" + std::to_string(load);
    return result;
}

backends::CloudProvider counting_native_provider() {
    static constexpr std::array<std::string_view, 0> no_options{};
    return {Backend::Gcs,
            KARU_CREDENTIALS_GCS,
            "GCS_NO_SIGN_REQUEST",
            false,
            no_options,
            counting_native_credentials,
            [](const backends::RequestContext&) {
                return std::expected<PreparedRequest, RequestError>{
                    PreparedRequest{"https://example.test", {}}};
            }};
}

struct CustomLoads {
    std::atomic<int> calls{0};
    std::atomic<std::int64_t> expires_at{0};
    bool per_object = false;
};

karu_status counting_custom_credentials(void* data, karu_credentials_kind, const char* path,
                                        karu_credentials* out) {
    auto& state = *static_cast<CustomLoads*>(data);
    state.calls.fetch_add(1, std::memory_order_relaxed);
    std::this_thread::sleep_for(std::chrono::milliseconds(state.per_object ? 0 : 20));
    *out = karu_credentials{};
    out->bearer_token = "custom";
    out->cache_prefix = state.per_object ? path : "/vsigs/bucket";
    out->expires_at = state.expires_at.load(std::memory_order_relaxed);
    return KARU_OK;
}

// Every range in flight was signed with the same generation and fails at
// once. Each failure invalidates that generation and resolves again.
template <typename Resolve, typename Invalidate>
void fail_together(Resolve resolve, Invalidate invalidate, std::uint64_t signed_with) {
    std::latch start(1);
    std::array<std::thread, 8> threads;
    std::array<std::uint64_t, 8> retried{};
    std::array<bool, 8> resolved{};
    for (std::size_t index = 0; index < threads.size(); ++index) {
        threads[index] = std::thread([&, index] {
            start.wait();
            invalidate(signed_with);
            resolved[index] = resolve(&retried[index]).has_value();
        });
    }
    start.count_down();
    for (std::thread& thread : threads)
        thread.join();
    for (std::size_t index = 0; index < threads.size(); ++index) {
        OK(resolved[index]);
        OK(retried[index] != 0 && retried[index] != signed_with);
    }
}

void credential_cache_generations() {
    SECTION("credential cache invalidation by generation");
    constexpr std::string_view path = "/vsigs/bucket/key";
    const ConfigSnapshot bare = must_freeze(ConfigBuilder(false));
    const backends::CloudProvider native_provider = counting_native_provider();

    g_native_loads.store(0, std::memory_order_relaxed);
    CredentialCache native_cache([] { return 1'000; });
    const auto resolve_native = [&](std::uint64_t* generation) {
        return native_cache.native(bare, native_provider, path, generation);
    };
    std::uint64_t native_signed = 0;
    OK(resolve_native(&native_signed).has_value());
    OK(native_signed != 0);
    fail_together(
        resolve_native,
        [&](std::uint64_t generation) {
            native_cache.invalidate(bare, native_provider, path, false, generation);
        },
        native_signed);
    EQ(g_native_loads.load(std::memory_order_relaxed), 2);

    // A failure signed with the reloaded generation drops it, and so does one
    // whose generation is unknown.
    std::uint64_t reloaded = 0;
    OK(resolve_native(&reloaded).has_value());
    native_cache.invalidate(bare, native_provider, path, false, reloaded);
    OK(resolve_native(nullptr).has_value());
    EQ(g_native_loads.load(std::memory_order_relaxed), 3);
    native_cache.invalidate(bare, native_provider, path, false);
    OK(resolve_native(nullptr).has_value());
    EQ(g_native_loads.load(std::memory_order_relaxed), 4);

    CustomLoads custom;
    custom.expires_at.store(5'000, std::memory_order_relaxed);
    ConfigBuilder custom_builder(false);
    OK(custom_builder.set_provider(KARU_CREDENTIALS_GCS, counting_custom_credentials, &custom,
                                   nullptr));
    const ConfigSnapshot custom_config = must_freeze(custom_builder);
    CredentialCache custom_cache([] { return 1'000; });
    const auto resolve_custom = [&](std::uint64_t* generation) {
        return custom_cache.custom(custom_config, KARU_CREDENTIALS_GCS, path, generation);
    };
    std::uint64_t custom_signed = 0;
    OK(resolve_custom(&custom_signed).has_value());
    OK(custom_signed != 0);
    fail_together(
        resolve_custom,
        [&](std::uint64_t generation) {
            custom_cache.invalidate(custom_config, backends::gcs_provider(), path, true,
                                    generation);
        },
        custom_signed);
    EQ(custom.calls.load(std::memory_order_relaxed), 2);
}

void credential_cache_failed_refresh() {
    SECTION("credential cache after a failed refresh");
    // The provider answers once and then only fails, as during an outage.
    struct Outage {
        int calls = 0;
        karu_status later = KARU_ERR_CREDENTIALS;
    } outage;
    const auto provider = [](void* data, karu_credentials_kind, const char*,
                             karu_credentials* out) -> karu_status {
        auto& state = *static_cast<Outage*>(data);
        if (++state.calls > 1)
            return state.later;
        out->bearer_token = "first";
        out->cache_prefix = "/vsigs/bucket";
        out->expires_at = 10'000;
        return KARU_OK;
    };
    ConfigBuilder builder(false);
    OK(builder.set_provider(KARU_CREDENTIALS_GCS, provider, &outage, nullptr));
    const ConfigSnapshot config = must_freeze(builder);
    std::int64_t now = 1'000;
    CredentialCache cache([&] { return now; });
    const auto resolve = [&] {
        return cache.custom(config, KARU_CREDENTIALS_GCS, "/vsigs/bucket/k");
    };
    OK(resolve().has_value());

    // Due for a refresh and still valid: a failure keeps them, and so does a
    // provider that succeeds with nothing.
    now = 9'999;
    for (const karu_status later : {KARU_ERR_CREDENTIALS, KARU_OK}) {
        outage.later = later;
        auto kept = resolve();
        OK(kept.has_value());
        if (kept)
            EQS(kept->bearer_token, "first");
    }
    // The failed service is not asked again for every request.
    EQ(outage.calls, 2);

    now = 10'000;
    outage.later = KARU_ERR_CREDENTIALS;
    OK(!resolve().has_value());
    EQ(outage.calls, 3);
}

void credential_cache_bound() {
    SECTION("credential cache bound");
    // A provider that scopes every object to itself must not grow the cache,
    // or the lookup that scans it, without bound.
    CustomLoads state;
    state.per_object = true;
    ConfigBuilder builder(false);
    OK(builder.set_provider(KARU_CREDENTIALS_GCS, counting_custom_credentials, &state, nullptr));
    const ConfigSnapshot config = must_freeze(builder);
    std::int64_t now = 1'000;
    CredentialCache cache([&] { return now; });
    const auto object = [](int index) { return "/vsigs/bucket/object-" + std::to_string(index); };
    const auto resolve = [&](int index) {
        OK(cache.custom(config, KARU_CREDENTIALS_GCS, object(index)).has_value());
    };

    // Expired entries are pruned before they count towards the bound, so a
    // second generation of objects fits beside the first.
    state.expires_at.store(now + 100, std::memory_order_relaxed);
    for (int index = 0; index < 1000; ++index)
        resolve(index);
    now += 200;
    state.expires_at.store(now + 3600, std::memory_order_relaxed);
    for (int index = 1000; index < 2000; ++index)
        resolve(index);
    resolve(1000);
    EQ(state.calls.load(std::memory_order_relaxed), 2000);

    // Live entries past the bound are dropped rather than kept.
    for (int index = 2000; index < 3100; ++index)
        resolve(index);
    const int filled = state.calls.load(std::memory_order_relaxed);
    resolve(3099);
    EQ(state.calls.load(std::memory_order_relaxed), filled);
    resolve(1000);
    EQ(state.calls.load(std::memory_order_relaxed), filled + 1);
}

} // namespace

void test_credential_gaps() {
    SECTION("fixture-only credential branches and null handles");
    null_accessors();
    oauth_response_shapes();
    oversized_credential_response();
    container_reply_without_secret();
    unterminated_sts_element();
    credential_process_without_access_key();
    ini_section_without_close();
    credential_cache_generations();
    credential_cache_failed_refresh();
    credential_cache_bound();
}

} // namespace karu::test
