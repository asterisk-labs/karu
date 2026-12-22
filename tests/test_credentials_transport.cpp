// Transport options that only a live endpoint can exercise: the proxy and user
// agent, the size probe's fallback when a server answers a range with a whole
// body, and malformed or cross-origin redirect targets guarded by
// KARU_HTTP_HEADERS.
#include "credential_support.hpp"
#include "karu/karu.hpp"
#include "test_support.hpp"

#include <array>
#include <cstddef>
#include <curl/curl.h>
#include <string>
#include <string_view>
#include <vector>

namespace karu::test {
namespace {

karu::Client make_client(const std::vector<std::pair<const char*, std::string>>& options) {
    auto config = karu::Config::empty().value();
    for (const auto& [name, value] : options) {
        if (!config.set(name, value))
            fail(__LINE__, std::string("could not set ") + name);
    }
    auto client = karu::Client::create(config);
    if (!client) {
        fail(__LINE__, "could not create client: " + client.error().message);
        return karu::Client::create(karu::Config::empty().value()).value();
    }
    return std::move(*client);
}

void size_probe_without_content_range() {
    // A server that answers "Range: bytes=0-0" with the whole body and only a
    // Content-Length still has to yield a size.
    const auto client = make_client({});
    auto object = karu::Object::parse(fixture_url("/size/length-only")).value();
    auto size = client.size(object);
    OK(size.has_value());
    if (size)
        EQ(*size, std::uint64_t{4096});

    // A locator window reports its own length without touching the network.
    auto windowed =
        karu::Object::parse("/vsisubfile/100_50," + fixture_url("/size/length-only")).value();
    auto window_size = client.size(windowed);
    OK(window_size.has_value());
    if (window_size)
        EQ(*window_size, std::uint64_t{50});

    // Error statuses map through the same table as a range read.
    auto missing = karu::Object::parse(fixture_url("/status/404")).value();
    auto missing_size = client.size(missing);
    OK(!missing_size.has_value());
    if (!missing_size)
        OK(missing_size.error().status == KARU_ERR_NOT_FOUND);
}

// Reads the fixture and returns the request it logged for this path.
std::string logged_read(const std::vector<std::pair<const char*, std::string>>& options,
                        const std::string& url, std::string_view path = "/range") {
    reset_fixture_requests(__LINE__);
    const auto client = make_client(options);
    auto object = karu::Object::parse(url).value();
    std::vector<std::byte> buffer(64);
    auto read = client.read_into(object, 0, buffer);
    if (!read)
        fail(__LINE__, url + ": " + read.error().message);
    return last_request(path);
}

// tests/test_tls.cpp covers the CA options, which plain HTTP never uses.
void proxy_and_user_agent_options() {
    // These would keep libcurl away from any proxy.
    const ScopedEnvironment lower_bypass{"no_proxy", nullptr};
    const ScopedEnvironment upper_bypass{"NO_PROXY", nullptr};
    // The host does not exist, so only the proxy can have answered.
    const std::string proxied = logged_read(
        {{"KARU_HTTP_PROXY", fixture_url("")}, {"KARU_HTTP_PROXY_CREDENTIALS", "user:secret"}},
        "http://object.invalid/range", "http://object.invalid/range");
    EQS(request_field(proxied, "proxy-authorization"), "Basic dXNlcjpzZWNyZXQ=");

    // An error about the proxy never shows its password.
    {
        const auto client = make_client({{"KARU_HTTP_PROXY", "http://127.0.0.1:9"},
                                         {"KARU_HTTP_PROXY_CREDENTIALS", "user:secret"},
                                         {"KARU_CONNECT_TIMEOUT", "1"},
                                         {"KARU_MAX_ATTEMPTS", "1"}});
        auto object = karu::Object::parse(fixture_url("/range")).value();
        std::vector<std::byte> buffer(64);
        auto read = client.read_into(object, 0, buffer);
        OK(!read.has_value());
        if (!read)
            OK(read.error().message.find("secret") == std::string::npos);
    }

    EQS(request_field(logged_read({}, fixture_url("/range")), "user-agent"),
        std::string("karu/") + karu_version_string());
    EQS(request_field(
            logged_read({{"KARU_HTTP_USER_AGENT", "karu-test-agent/1"}}, fixture_url("/range")),
            "user-agent"),
        "karu-test-agent/1");
    EQS(request_field(logged_read({{"KARU_HTTP_USER_AGENT", ""}}, fixture_url("/range")),
                      "user-agent"),
        "");
}

void redirect_origin_validation() {
    // With KARU_HTTP_HEADERS set, a redirect that leaves the origin is refused
    // before the target is contacted. Every malformed or different-origin
    // target below must fail closed.
    static constexpr std::array<const char*, 7> blocked{
        "/redirect/ipv6",          // bracketed IPv6 host with a port
        "/redirect/ipv6-unclosed", // '[' with no closing ']'
        "/redirect/ipv6-trailing", // text after ']' that is not a port
        "/redirect/bad-port",      // port outside the 16-bit range
        "/redirect/empty-port",    // trailing ':' with no digits
        "/redirect/scheme",        // a scheme that is not http or https
        "/redirect/no-host",       // an authority that is only a port
    };
    const auto guarded =
        make_client({{"KARU_HTTP_HEADERS", "X-Karu-Probe: sentinel"}, {"KARU_MAX_ATTEMPTS", "1"}});
    for (const char* route : blocked) {
        auto object = karu::Object::parse(fixture_url(route)).value();
        std::vector<std::byte> buffer(16);
        auto read = guarded.read_into(object, 0, buffer);
        OK(!read.has_value());
        if (!read) {
            OK(read.error().status == KARU_ERR_HTTP);
            if (read.error().message.find("cross-origin redirect blocked") == std::string::npos)
                fail(__LINE__, std::string(route) +
                                   " was refused for the wrong reason: " + read.error().message);
        }
    }

    // Some libcurl backends pass an empty Location header to the callback and
    // others treat the response as a plain 302. Both outcomes fail safely: an
    // empty header has no redirect target to validate or follow.
    {
        auto object = karu::Object::parse(fixture_url("/redirect/empty-location")).value();
        std::vector<std::byte> buffer(16);
        auto read = guarded.read_into(object, 0, buffer);
        OK(!read.has_value());
        if (!read)
            OK(read.error().status == KARU_ERR_HTTP);
    }

    // Without user headers the same redirects are followed, and fail only
    // because their targets do not answer. The point is that the guard is not
    // armed, so the failure must not be the cross-origin message.
    const auto open_client =
        make_client({{"KARU_MAX_ATTEMPTS", "1"}, {"KARU_CONNECT_TIMEOUT", "1"}});
    auto object = karu::Object::parse(fixture_url("/redirect/ipv6")).value();
    std::vector<std::byte> buffer(16);
    auto read = open_client.read_into(object, 0, buffer);
    OK(!read.has_value());
    if (!read)
        OK(read.error().message.find("cross-origin redirect blocked") == std::string::npos);
}

void negotiated_http_versions() {
    const auto read_with = [](const char* version) {
        const auto client = make_client({{"KARU_HTTP_VERSION", version},
                                         {"KARU_MAX_ATTEMPTS", "1"},
                                         {"KARU_CONNECT_TIMEOUT", "2"}});
        auto object = karu::Object::parse(fixture_url("/range")).value();
        std::vector<std::byte> buffer(48);
        return client.read_into(object, 16, buffer);
    };
    OK(read_with("AUTO").has_value());
    OK(read_with("1.1").has_value());

    // Plain HTTP keeps HTTP/1.1 unless the client claims to know better, which
    // this fixture then refuses. libcurl without HTTP/2, as vcpkg builds it for
    // the Windows job, refuses all three options.
    const bool http2 = (curl_version_info(CURLVERSION_NOW)->features & CURL_VERSION_HTTP2) != 0;
    OK(read_with("2").has_value() == http2);
    OK(read_with("2TLS").has_value() == http2);
    const auto claimed = read_with("2PRIOR_KNOWLEDGE");
    OK(!claimed.has_value());
    if (!claimed && !http2)
        OK(claimed.error().message.find("CURLOPT_HTTP_VERSION") != std::string::npos);
}

void size_probe_without_credentials() {
    // The size probe builds its request through the same signer as a read, so a
    // cloud object with no credentials fails during preparation rather than on
    // the wire.
    auto config = karu::Config::empty().value();
    OK(config.set("AWS_S3_ENDPOINT", "127.0.0.1:" + std::to_string(fixture_port())).has_value());
    OK(config.set("AWS_HTTPS", "NO").has_value());
    OK(config.set("AWS_VIRTUAL_HOSTING", "NO").has_value());
    const auto client = karu::Client::create(config).value();
    auto object = karu::Object::parse("s3://bucket/key").value();
    auto size = client.size(object);
    OK(!size.has_value());
    if (!size) {
        OK(size.error().status == KARU_ERR_CREDENTIALS);
        OK(size.error().message.find("AWS_ACCESS_KEY_ID") != std::string::npos);
    }
    std::vector<std::byte> buffer(16);
    auto read = client.read_into(object, 0, buffer);
    OK(!read.has_value());
    if (!read)
        OK(read.error().status == KARU_ERR_CREDENTIALS);
}

} // namespace

void test_transport_options() {
    SECTION("transport options, size fallback and redirect origins");
    size_probe_without_content_range();
    size_probe_without_credentials();
    proxy_and_user_agent_options();
    negotiated_http_versions();
    redirect_origin_validation();
}

} // namespace karu::test
