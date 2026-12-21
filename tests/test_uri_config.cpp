#include "backends/credentials.hpp"
#include "karu/karu.h"
#include "test_support.hpp"

#include <clocale>
#include <cstdlib>
#include <filesystem>
#include <string>

#ifdef _WIN32
#include <windows.h>
#endif

namespace karu::test {

void test_uri_identity() {
    SECTION("URI identity");
    auto local = must_resolve("file:///tmp/a.bin");
    EQ(local.backend, karu::Backend::File);
    EQS(local.target, "/tmp/a.bin");

    auto s3 = must_resolve("s3://bucket/a//b c.tif");
    EQ(s3.backend, karu::Backend::S3);
    EQS(s3.container, "bucket");
    EQS(s3.key, "a//b c.tif");
    EQS(s3.canonical_uri, "/vsis3/bucket/a//b c.tif");

    auto gcs = must_resolve("/vsigs/bucket/key");
    EQ(gcs.backend, karu::Backend::Gcs);
    EQS(gcs.canonical_uri, "/vsigs/bucket/key");

    auto azure = must_resolve("/vsiadls/container/a/b");
    EQ(azure.backend, karu::Backend::Azure);
    OK(azure.azure_dfs);

    auto source = must_resolve("source://account/product/a//b c.tif");
    EQ(source.backend, karu::Backend::Source);
    EQS(source.container, "account");
    EQS(source.key, "product/a//b c.tif");
    EQS(source.canonical_uri, "/vsisource/account/product/a//b c.tif");
    OK(!karu::resolve("source://account/product"));

    auto http = must_resolve("/vsicurl/https://example.test/a?x=1");
    EQ(http.backend, karu::Backend::Http);
    EQS(http.target, "https://example.test/a?x=1");

    OK(!karu::resolve("/vsis3_streaming/bucket/key"));
    OK(!karu::resolve("/vsicurl_streaming/https://example.test/a"));

    auto localhost = must_resolve("file://LocalHost/tmp/a%20b%23.bin");
    EQS(localhost.target, "/tmp/a b#.bin");
    EQS(localhost.canonical_uri, "file:///tmp/a%20b%23.bin");
    EQS(must_resolve("file://C:/data/a.bin").target, "C:/data/a.bin");
#ifdef _WIN32
    EQS(must_resolve("file:///C:/data/a.bin").target, "C:/data/a.bin");
#endif
    // The canonical URI must resolve to the same file, not to a window.
    auto again = must_resolve("file:///tmp/a%25%23bytes=0-1");
    auto reparsed = must_resolve(again.canonical_uri);
    EQS(reparsed.target, "/tmp/a%#bytes=0-1");
    EQ(reparsed.window_length, again.window_length);
    for (const char* rejected :
         {"file://host/etc/hosts", "file://user@localhost/tmp/a", "file://localhost",
          "file:///tmp/a%2", "file:///tmp/a%zz", "file:///tmp/a%00b"}) {
        OK(!karu::resolve(rejected));
    }

    auto pull_request = must_resolve("hf://datasets/org/repo@refs%2Fpr%2F1/data/a b.bin");
    EQS(pull_request.target, "/datasets/org/repo/resolve/refs%2Fpr%2F1/data/a%20b.bin");
    EQS(must_resolve("hf://Org_1/my.repo-2/f").target, "/Org_1/my.repo-2/resolve/main/f");
    // The owner and the name each have up to 96 characters.
    const std::string longest(96, 'r');
    OK(karu::resolve("hf://" + std::string(40, 'o') + "/" + std::string(60, 'r') + "/f"));
    OK(karu::resolve("hf://" + longest + "/" + longest + "/f"));
    OK(!karu::resolve("hf://org/" + longest + "r/f"));
    OK(!karu::resolve("hf://" + longest + "o/repo/f"));
    for (const char* rejected :
         {"hf://org/repo#x/file", "hf://org/repo?x/file", "hf://org/re--po/file",
          "hf://org/re..po/file", "hf://-org/repo/file", "hf://org/repo./file",
          "hf://or:g/repo/file", "hf://org/repo@main%/file", "hf://datasets/o%2Fg/repo/file"}) {
        OK(!karu::resolve(rejected));
    }

    // A crafted bucket must not be able to change the request URL. Provider naming
    // rules stay with the provider, so legacy and S3-compatible names still resolve.
    for (const char* accepted : {"s3://my.bucket-1/k", "/vsis3/123/k", "s3://Legacy_Bucket/k",
                                 "s3://ab/k", "gs://bucket_with_underscores/k", "az://$root/b",
                                 "abfs://file-system-1/p", "source://Account_1/product/key"}) {
        OK(karu::resolve(accepted));
    }
    for (const char* rejected :
         {"s3://2130706433?/k", "s3://a@b/k", "s3://host:80/k", "s3://buc ket/k",
          "s3://bucket\r\n/k", "s3://back\\slash/k", "s3://a%2Fb/k", "s3://[::1]/k", "/vsis3/b?x/k",
          "gs://x#y/k", "gs://a@bucket/k", "az://c?x/b", "abfs://fs@account.dfs.core.windows.net/p",
          "/vsiaz/c:1/b", "source://acc?ount/product/key", "source://acc@ount/product/key"}) {
        OK(!karu::resolve(rejected));
    }
    // Only the container is constrained; the key keeps its characters.
    EQS(must_resolve("az://container/c?x/b").key, "c?x/b");
}

void test_windows() {
    SECTION("windows");
    auto object = must_resolve("/vsisubfile/5_10,s3://bucket/key#bytes=100-199");
    EQ(object.window_offset, 105u);
    EQ(object.window_length, 10u);
    EQS(object.canonical_uri, "/vsis3/bucket/key");
    OK(karu::resolve("/vsisubfile/1000_-1,/tmp/a")->window_length == karu::TO_END);
    OK(!karu::resolve("https://example.test/a#bytes=10-4"));
    OK(!karu::resolve("/vsisubfile/1_2"));
    // The window end must stay representable, or reads at its tail would wrap.
    OK(!karu::resolve("/vsisubfile/18446744073709551000_1000,/tmp/a"));
    OK(!karu::resolve("/vsisubfile/1000_18446744073709551000,/tmp/a#bytes=18446744073709550000-"));
    auto last = must_resolve("/vsisubfile/18446744073709551000_615,/tmp/a");
    EQ(last.window_length, 615u);

    auto source =
        must_resolve("/vsisubfile/1048576_8388608,/vsisource/account/product/archive.cozip");
    EQ(source.backend, karu::Backend::Source);
    EQ(source.window_offset, 1048576u);
    EQ(source.window_length, 8388608u);
    EQS(source.canonical_uri, "/vsisource/account/product/archive.cozip");

    std::string nested = "/tmp/a";
    for (int depth = 0; depth < 16; ++depth)
        nested = "/vsisubfile/0_1," + nested;
    OK(karu::resolve(nested));
    nested = "/vsisubfile/0_1," + nested;
    OK(!karu::resolve(nested));
}

void test_config_precedence() {
    SECTION("configuration precedence");
    set_env("AWS_ENDPOINT_URL", "env-general.test");
    set_env("AWS_ENDPOINT_URL_S3", "env-s3.test");
    karu::ConfigBuilder builder(true);
    unset_env("AWS_ENDPOINT_URL");
    unset_env("AWS_ENDPOINT_URL_S3");

    auto snapshot = must_freeze(builder);
    EQS(snapshot.option("/vsis3/a/k", "AWS_S3_ENDPOINT"), "env-s3.test");

#ifdef _WIN32
    // Python and R write variables through their own C runtime, which updates
    // the process environment but not the copy Karu's runtime took at startup.
    SetEnvironmentVariableW(L"AWS_ENDPOINT_URL_S3", L"process-\u00e9.test");
    karu::ConfigBuilder process(true);
    SetEnvironmentVariableW(L"AWS_ENDPOINT_URL_S3", nullptr);
    EQS(must_freeze(process).option("/vsis3/a/k", "AWS_S3_ENDPOINT"), "process-\xc3\xa9.test");
#endif

    OK(builder.set("AWS_ENDPOINT_URL", "explicit.test"));
    OK(builder.set_path("s3://a/", "AWS_ENDPOINT_URL_S3", "bucket.test"));
    OK(builder.set_path("/vsis3/a/private/", "AWS_S3_ENDPOINT", "private.test"));
    snapshot = must_freeze(builder);
    EQS(snapshot.option("/vsis3/b/k", "AWS_S3_ENDPOINT"), "explicit.test");
    EQS(snapshot.option("/vsis3/a/public/k", "AWS_S3_ENDPOINT"), "bucket.test");
    EQS(snapshot.option("s3://a/private/x", "AWS_S3_ENDPOINT"), "private.test");
    EQS(snapshot.option("s3://ab/private/x", "AWS_S3_ENDPOINT"), "explicit.test");

    OK(builder.set_path("s3://a/private", "AWS_REGION", "ap-south-1"));
    snapshot = must_freeze(builder);
    EQS(snapshot.option("s3://a/private/x", "AWS_REGION"), "ap-south-1");
    EQS(snapshot.option("s3://a/private-copy/x", "AWS_REGION"), "");

    OK(builder.set("SOURCE_PROXY_URL", "https://proxy.source.test"));
    OK(builder.set_path("source://account/product/", "SOURCE_ENDPOINT",
                        "https://product.source.test"));
    snapshot = must_freeze(builder);
    EQS(snapshot.option("/vsisource/other/product/key", "SOURCE_ENDPOINT"),
        "https://proxy.source.test");
    EQS(snapshot.option("/vsisource/account/product/key", "SOURCE_ENDPOINT"),
        "https://product.source.test");

    OK(builder.set("AWS_DEFAULT_REGION", "eu-west-1"));
    OK(builder.set_path("/vsis3/a/", "AWS_DEFAULT_PROFILE", "bucket-profile"));
    OK(builder.set("AWS_SHARED_CREDENTIALS_FILE", "/credentials"));
    snapshot = must_freeze(builder);
    EQS(snapshot.option("/vsis3/b/k", "AWS_REGION"), "eu-west-1");
    EQS(snapshot.option("/vsis3/a/k", "AWS_PROFILE"), "bucket-profile");
    EQS(snapshot.option("/vsis3/a/k", "AWS_SHARED_CREDENTIALS_FILE"), "/credentials");

    karu::ConfigBuilder vocabulary(false);
    OK(vocabulary.set("GCS_PRIVATE_KEY_FILE", "/key.pem"));
    OK(vocabulary.set("GCS_CLIENT_EMAIL", "reader@example.test"));
    OK(vocabulary.set("GCS_SCOPE", "scope"));
    OK(vocabulary.set("GCS_METADATA_DISABLED", "NO"));
    OK(vocabulary.set("AZURE_IMDS_OBJECT_ID", "identity"));
    OK(vocabulary.set("SOURCE_PROFILE", "source-coop"));
    OK(vocabulary.set("KARU_HTTP_VERSION", "2TLS"));
    OK(vocabulary.set("CURL_CA_BUNDLE", "/certificates.pem"));
    OK(vocabulary.set("KARU_HTTP_PROXY", "http://proxy.example.test:8080"));
    OK(vocabulary.set("KARU_HTTP_USER_AGENT", "karu-test"));
    OK(vocabulary.set("KARU_REQUEST_TIMEOUT", "17"));
    OK(vocabulary.freeze());
    EQ(must_freeze(vocabulary).client_options().request_timeout_seconds, 17L);

    RequestBuilder http_builder(must_freeze(vocabulary));
    auto http_request =
        http_builder.prepare(Locator{must_resolve("https://example.test/object")}, 0, 1);
    OK(http_request.has_value());
    if (http_request) {
        EQ(http_request->http.version, HttpVersion::Http2Tls);
        EQS(http_request->http.ca_bundle, "/certificates.pem");
        EQS(http_request->http.proxy, "http://proxy.example.test:8080");
        EQS(http_request->http.user_agent, "karu-test");
    }

    RequestBuilder default_http_builder(must_freeze(ConfigBuilder(false)));
    auto default_http =
        default_http_builder.prepare(Locator{must_resolve("https://example.test/object")}, 0, 1);
    OK(default_http.has_value());
    if (default_http)
        OK(default_http->http.user_agent.starts_with("karu/"));

    ConfigBuilder no_user_agent(false);
    OK(no_user_agent.set("KARU_HTTP_USER_AGENT", ""));
    EQS(must_freeze(no_user_agent).http_options("https://example.test").user_agent, "");

#if defined(__linux__) || defined(__APPLE__)
    {
        ScopedEnvironment karu_ca("KARU_HTTP_CA_BUNDLE", nullptr);
        ScopedEnvironment curl_ca("CURL_CA_BUNDLE", nullptr);
        ScopedEnvironment ssl_ca("SSL_CERT_FILE", nullptr);
        ScopedEnvironment ca_path("KARU_HTTP_CA_PATH", nullptr);
        ConfigBuilder detected(true);
        const auto options = must_freeze(detected).http_options("https://example.test");
        // Minimal containers legitimately have no system CA package. When a
        // bundle is detected, it must name a real file; absence is also a valid
        // result and libcurl may still use its compiled-in trust configuration.
        if (!options.ca_bundle.empty())
            OK(std::filesystem::is_regular_file(options.ca_bundle));

        OK(detected.set("KARU_HTTP_CA_PATH", "/custom/certificates"));
        const auto overridden = must_freeze(detected).http_options("https://example.test");
        OK(overridden.ca_bundle.empty());
        EQS(overridden.ca_path, "/custom/certificates");
    }
#endif

    // Model a Debian build: a default bundle beside a hashed default directory.
    {
        using backends::CaDefault;
        const backends::CurlCaSupport debian{.version = 0x080500,
                                             .tls = "OpenSSL/3.0.13",
                                             .default_ca_path = true,
                                             .default_bundle = true,
                                             .hashed_ca_directory = true};
        HttpRequestOptions system;
        system.ca_bundle = "/etc/ssl/certs/ca-certificates.crt";
        system.system_ca_bundle = true;
        EQ(backends::ca_default_to_clear(HttpRequestOptions{}, debian), CaDefault::bundle);
        EQ(backends::ca_default_to_clear(system, debian), CaDefault::bundle);

        // A configured bundle is used alone, so libcurl can cache it.
        HttpRequestOptions bundle;
        bundle.ca_bundle = "/opt/certificates.pem";
        EQ(backends::ca_default_to_clear(bundle, debian), CaDefault::directory);
        HttpRequestOptions directory = bundle;
        directory.ca_path = "/etc/ssl/certs";
        EQ(backends::ca_default_to_clear(directory, debian), CaDefault::none);

        // Without hashed certificates the bundle is cached instead, if there is one.
        backends::CurlCaSupport unhashed = debian;
        unhashed.hashed_ca_directory = false;
        EQ(backends::ca_default_to_clear(system, unhashed), CaDefault::directory);
        EQ(backends::ca_default_to_clear(HttpRequestOptions{}, unhashed), CaDefault::directory);
        unhashed.default_bundle = false;
        EQ(backends::ca_default_to_clear(HttpRequestOptions{}, unhashed), CaDefault::none);

        backends::CurlCaSupport no_directory = unhashed;
        no_directory.default_ca_path = false;
        EQ(backends::ca_default_to_clear(bundle, no_directory), CaDefault::none);

        // Only the bundle needs the 7.87 cache; directory lookups do not.
        backends::CurlCaSupport before_cache = debian;
        before_cache.version = 0x075600;
        EQ(backends::ca_default_to_clear(bundle, before_cache), CaDefault::none);
        EQ(backends::ca_default_to_clear(system, before_cache), CaDefault::bundle);

        // Leave other TLS backends unchanged.
        for (const char* tls : {"Schannel", "SecureTransport (LibreSSL/3.3.6)", "GnuTLS/3.8.3",
                                "(OpenSSL/3.0.13) Schannel"}) {
            backends::CurlCaSupport other = debian;
            other.tls = tls;
            EQ(backends::ca_default_to_clear(system, other), CaDefault::none);
            EQ(backends::ca_default_to_clear(bundle, other), CaDefault::none);
        }
    }

    // A config is snapshotted by the client, so later builder mutations do
    // not mutate a running transport.
    karu_config* c_config = nullptr;
    karu_client* client = nullptr;
    EQ(karu_config_create_empty(&c_config), KARU_OK);
    EQ(karu_config_set_option(c_config, "KARU_CONCURRENCY", "7"), KARU_OK);
    EQ(karu_client_create(c_config, &client), KARU_OK);
    EQ(karu_config_set_option(c_config, "KARU_CONCURRENCY", "19"), KARU_OK);
    EQ(karu_client_concurrency(client), 7);
    karu_client_free(client);
    karu_config_free(c_config);

    karu::ConfigBuilder invalid(false);
    OK(!must_freeze(invalid).discover_default_credentials());
    OK(!invalid.set("AWS_REGOIN", "us-east-1"));

    karu::ConfigBuilder invalid_timeout(false);
    OK(invalid_timeout.set("KARU_REQUEST_TIMEOUT", "86401"));
    OK(!invalid_timeout.freeze());

    // Check the default, bounds and client-wide scope of KARU_IO_THREADS.
    EQ(must_freeze(karu::ConfigBuilder(false)).client_options().io_threads, 4);
    karu::ConfigBuilder one_loop(false);
    OK(one_loop.set("KARU_IO_THREADS", "1"));
    EQ(must_freeze(one_loop).client_options().io_threads, 1);
    for (const char* rejected : {"0", "65", "four"}) {
        karu::ConfigBuilder invalid_loops(false);
        OK(invalid_loops.set("KARU_IO_THREADS", rejected));
        OK(!invalid_loops.freeze());
    }
    karu::ConfigBuilder scoped_loops(false);
    OK(!scoped_loops.set_path("/vsis3/bucket/", "KARU_IO_THREADS", "2"));

#ifdef _WIN32
    constexpr const char* home_name = "USERPROFILE";
#else
    constexpr const char* home_name = "HOME";
#endif
    const char* old_home_value = std::getenv(home_name);
    const std::string old_home = old_home_value == nullptr ? "" : old_home_value;
    set_env(home_name, "/snapshot-home");
    karu::ConfigBuilder home_builder(true);
    set_env(home_name, "/changed-home");
    auto home_snapshot = must_freeze(home_builder);
    OK(home_snapshot.discover_default_credentials());
    EQS(home_snapshot.expand_user_path("~"), "/snapshot-home");
    EQS(home_snapshot.default_aws_path("credentials"), "/snapshot-home/.aws/credentials");
    if (old_home_value == nullptr)
        unset_env(home_name);
    else
        set_env(home_name, old_home.c_str());

    // Option names and header values are ASCII whatever the host locale: tr_TR
    // folds 'i' to a non-ASCII byte, and macOS UTF-8 locales treat 0xA0, the
    // last byte of U+00E0 in UTF-8, as space. setlocale is process-wide, so this
    // runs before any client has started threads.
    const auto locale_independent = [] {
        EQS(canonical_option_name("aws_region"), "AWS_REGION");
        ConfigBuilder headers(false);
        OK(headers.set("karu_http_headers", "X-Name: caf\xC3\xA0"));
        const auto parsed = must_freeze(headers).configured_headers();
        OK(parsed.size() == 1 && parsed.front().value == "caf\xC3\xA0");
    };
    const std::string previous_locale = std::setlocale(LC_CTYPE, nullptr);
    locale_independent();
    for (const char* name : {"tr_TR.ISO8859-9", "tr_TR.iso88599", "tr_TR.UTF-8", "en_US.UTF-8"}) {
        if (std::setlocale(LC_CTYPE, name) != nullptr)
            locale_independent();
    }
    std::setlocale(LC_CTYPE, previous_locale.c_str());
}

} // namespace karu::test
