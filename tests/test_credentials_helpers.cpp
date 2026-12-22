// The helpers every credential backend shares: src/backends/credentials.cpp and
// the provider-independent half of src/backends/aws_profile.cpp.
#include "backends/aws_profile.hpp"
#include "backends/credentials.hpp"
#include "backends/url.hpp"
#include "credential_support.hpp"
#include "karu/karu.h"
#include "test_support.hpp"

#include <chrono>
#include <clocale>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace karu::test {
namespace {

using backends::Header;

template <typename Value>
void expect_error(int line, const std::expected<Value, RequestError>& result, karu_status status,
                  std::string_view message) {
    if (result) {
        fail(line, "expected the error '" + std::string(message) + "' but the call succeeded");
        return;
    }
    ok_at(line, result.error().status == status, "error status");
    string_at(line, result.error().message, message, "error message");
}

template <typename Value>
void expect_error_prefix(int line, const std::expected<Value, RequestError>& result,
                         karu_status status, std::string_view prefix) {
    if (result) {
        fail(line, "expected an error starting with '" + std::string(prefix) + "'");
        return;
    }
    ok_at(line, result.error().status == status, "error status");
    if (result.error().message.starts_with(prefix))
        ok_at(line, true, "error message prefix");
    else
        fail(line,
             "'" + result.error().message + "' does not start with '" + std::string(prefix) + "'");
}

void expect_text(int line, const std::optional<std::string>& actual, std::string_view expected) {
    if (!actual) {
        fail(line, "expected '" + std::string(expected) + "' but the key was missing");
        return;
    }
    string_at(line, *actual, expected, "json_string");
}

void expect_no_text(int line, const std::optional<std::string>& actual) {
    if (actual)
        fail(line, "expected no value but got '" + *actual + "'");
    else
        ok_at(line, true, "json_string is nullopt");
}

void expect_number(int line, const std::optional<std::int64_t>& actual, std::int64_t expected) {
    if (!actual) {
        fail(line, "expected " + std::to_string(expected) + " but the key was missing");
        return;
    }
    if (*actual == expected)
        ok_at(line, true, "json_integer");
    else
        fail(line, "expected " + std::to_string(expected) + " but got " + std::to_string(*actual));
}

void expect_no_number(int line, const std::optional<std::int64_t>& actual) {
    if (actual)
        fail(line, "expected no value but got " + std::to_string(*actual));
    else
        ok_at(line, true, "json_integer is nullopt");
}

// std::time can tick while a token request is in flight, so lifetimes are
// asserted as an inclusive window rather than a single instant.
void expect_expiry(int line, std::int64_t actual, std::int64_t before, std::int64_t after,
                   std::int64_t lifetime) {
    if (actual >= before + lifetime && actual <= after + lifetime)
        ok_at(line, true, "expires_at window");
    else
        fail(line, "expires_at " + std::to_string(actual) + " is outside [" +
                       std::to_string(before + lifetime) + ", " + std::to_string(after + lifetime) +
                       "]");
}

std::int64_t now_seconds() {
    return static_cast<std::int64_t>(std::time(nullptr));
}

// Keep the developer's proxy out of the requests that are not local.
struct DirectTransport {
    ScopedEnvironment lower_http{"http_proxy", nullptr};
    ScopedEnvironment upper_http{"HTTP_PROXY", nullptr};
    ScopedEnvironment lower_all{"all_proxy", nullptr};
    ScopedEnvironment upper_all{"ALL_PROXY", nullptr};
    ScopedEnvironment lower_bypass{"no_proxy", "*"};
    ScopedEnvironment upper_bypass{"NO_PROXY", "*"};
};

// The proxy case is the one transport case that must NOT bypass proxies:
// NO_PROXY="*" makes libcurl ignore CURLOPT_PROXY entirely.
struct ProxiedTransport {
    ScopedEnvironment lower_http{"http_proxy", nullptr};
    ScopedEnvironment upper_http{"HTTP_PROXY", nullptr};
    ScopedEnvironment lower_all{"all_proxy", nullptr};
    ScopedEnvironment upper_all{"ALL_PROXY", nullptr};
    ScopedEnvironment lower_bypass{"no_proxy", nullptr};
    ScopedEnvironment upper_bypass{"NO_PROXY", nullptr};
};

// path_exists and read_text_file

void test_file_helpers() {
    SECTION("credential file helpers");
    const TempTree tree("helpers_files");
    const std::string present = tree.write("present.txt", "x");
    const std::string missing = tree.absent("no-such-file.txt");

    auto file_exists = backends::path_exists(present, "unit");
    OK(file_exists.has_value());
    if (file_exists)
        OK(*file_exists);
    auto directory_exists = backends::path_exists(tree.root(), "unit");
    OK(directory_exists.has_value());
    if (directory_exists)
        OK(*directory_exists);
    auto absent_exists = backends::path_exists(missing, "unit");
    OK(absent_exists.has_value());
    if (absent_exists)
        OK(!*absent_exists);
    // The empty path is the hermeticity anchor for read_aws_profile: with an
    // empty home directory default_aws_path() returns "" and must not error.
    auto empty_exists = backends::path_exists("", "unit");
    OK(empty_exists.has_value());
    if (empty_exists)
        OK(!*empty_exists);

    // A path far past NAME_MAX sets an error_code on POSIX; the MS STL may report
    // "not found" instead, so only the POSIX message is pinned.
    const std::string oversized_path(5000, 'x');
    auto inspected = backends::path_exists(oversized_path, "AWS config file");
    OK(!inspected.has_value() || *inspected == false);
#ifndef _WIN32
    expect_error_prefix(__LINE__, inspected, KARU_ERR_CREDENTIALS,
                        "AWS config file: cannot inspect '");
#endif

    auto unopenable = backends::read_text_file(missing, "AWS config");
    expect_error(__LINE__, unopenable, KARU_ERR_CREDENTIALS,
                 "AWS config: cannot open '" + missing + "'");

    // 1 MiB is exactly 256 reads of 4096 bytes, so the cap falls on a chunk boundary.
    const std::string exact = tree.write("exact.bin", std::string(1u << 20, 'a'));
    auto at_limit = backends::read_text_file(exact, "blob");
    OK(at_limit.has_value());
    if (at_limit)
        EQ(at_limit->size(), 1u << 20);

    const std::string over = tree.write("over.bin", std::string(1'100'000, 'x'));
    auto past_limit = backends::read_text_file(over, "blob");
    expect_error(__LINE__, past_limit, KARU_ERR_CREDENTIALS, "blob: file exceeds 1 MiB");

    // The path is UTF-8 whatever the platform's code page, as path_exists
    // already assumes.
    const std::string accented = tree.write("Jos\xc3\xa9/credentials", "[default]\n");
    auto accented_read = backends::read_text_file(accented, "AWS shared credentials");
    OK(accented_read.has_value());
    if (accented_read)
        EQS(*accented_read, "[default]\n");

    // Binary mode: embedded NULs and CR survive, which is what lets a real ini
    // file carry a credential_process command containing a NUL.
    const std::string raw("a\0b\r\nc\0d\n", 9);
    const std::string binary = tree.write("bin.txt", raw);
    auto roundtrip = backends::read_text_file(binary, "blob");
    OK(roundtrip.has_value());
    if (roundtrip) {
        EQ(roundtrip->size(), 9u);
        OK(*roundtrip == raw);
    }
}

// json_string and json_integer

void test_json_scanner() {
    SECTION("credential JSON scanning");
    expect_text(__LINE__, backends::json_string(R"({"a":"one","b"  :  "two"})", "a"), "one");
    expect_text(__LINE__, backends::json_string(R"({"a":"one","b"  :  "two"})", "b"), "two");

    // Only top-level keys match. A key that also appears as a value, or inside
    // a nested object that sorts first (jq -S), never shadows the real binding.
    expect_text(__LINE__, backends::json_string(R"({"x":"name","name":"real"})", "name"), "real");
    expect_text(__LINE__,
                backends::json_string(
                    R"({"credential_source":{"format":{"type":"text"}},"type":"external_account"})",
                    "type"),
                "external_account");
    expect_text(__LINE__, backends::json_string(R"({"a":["}",{"name":"x"}],"name":"y"})", "name"),
                "y");
    expect_no_text(__LINE__, backends::json_string(R"({"outer":{"name":"nested"}})", "name"));
    // A malformed member ends the scan rather than resynchronising on a later
    // textual match.
    expect_no_text(__LINE__, backends::json_string(R"({"k" 1, "k": "v"})", "k"));
    expect_no_text(__LINE__, backends::json_string(R"({"a":"1" "k":"v"})", "k"));
    expect_no_text(__LINE__, backends::json_string(R"("name")", "name"));
    expect_no_text(__LINE__, backends::json_string(R"(["name","x"])", "name"));

    // A value that is not a string is "missing", never a coercion.
    expect_no_text(__LINE__, backends::json_string(R"({"n":5})", "n"));
    expect_no_text(__LINE__, backends::json_string(R"({"n":{"i":1}})", "n"));
    expect_no_text(__LINE__, backends::json_string(R"({"n":)", "n"));

    expect_text(__LINE__, backends::json_string(R"({"s":"q\"b\\s\/f\b\f\n\r\t."})", "s"),
                "q\"b\\s/f\b\f\n\r\t.");

    // \u and every other escape are deliberately unsupported: a response whose
    // field carries one reads as missing rather than as a bad decode.
    expect_no_text(__LINE__, backends::json_string(R"({"s":"\A"})", "s"));
    expect_no_text(__LINE__, backends::json_string(R"({"s":"\x41"})", "s"));
    expect_no_text(__LINE__, backends::json_string("{\"s\":\"abc\\", "s"));
    expect_no_text(__LINE__, backends::json_string("{\"s\":\"abc", "s"));

    expect_no_text(__LINE__, backends::json_string(R"({"a":"1"})", "b"));
    expect_no_text(__LINE__, backends::json_string("", "b"));
    expect_no_text(__LINE__, backends::json_string("not json at all", "b"));

    expect_number(__LINE__, backends::json_integer(R"({"n":"900"})", "n"), 900);
    expect_number(__LINE__, backends::json_integer(R"({"n":"-17"})", "n"), -17);
    expect_number(__LINE__, backends::json_integer(R"({"n":"4294967296"})", "n"), 4'294'967'296);
    expect_no_number(__LINE__, backends::json_integer(R"({"n":"42x"})", "n"));
    expect_no_number(__LINE__, backends::json_integer(R"({"n":"abc"})", "n"));

    expect_number(__LINE__, backends::json_integer(R"({"n": 3600})", "n"), 3600);
    expect_number(__LINE__, backends::json_integer(R"({"n":-17})", "n"), -17);
    expect_number(__LINE__, backends::json_integer(R"({"expires_in":900,"x":1})", "expires_in"),
                  900);
    expect_number(__LINE__, backends::json_integer(R"({"n":9007199254740993})", "n"),
                  9'007'199'254'740'993);

    expect_no_number(__LINE__, backends::json_integer(R"({"a":1})", "n"));
    expect_no_number(__LINE__, backends::json_integer(R"({"n"})", "n"));
    expect_no_number(__LINE__, backends::json_integer(R"({"n": true})", "n"));
    expect_no_number(__LINE__, backends::json_integer(R"({"n": })", "n"));
    expect_no_number(__LINE__, backends::json_integer(R"({"n": 1.5})", "n"));

    const auto source = backends::json_object(
        R"({"credential_source":{"url":"u","headers":{"A":"1","B":"x\"y"}},"n":{}})",
        "credential_source");
    OK(source.has_value());
    if (source) {
        expect_text(__LINE__, backends::json_string(*source, "url"), "u");
        const auto headers = backends::json_object(*source, "headers");
        OK(headers.has_value());
        if (headers) {
            const auto members = backends::json_string_members(*headers);
            OK(members.has_value());
            if (members && members->size() == 2) {
                EQS((*members)[0].first, "A");
                EQS((*members)[0].second, "1");
                EQS((*members)[1].first, "B");
                EQS((*members)[1].second, "x\"y");
            } else {
                fail(__LINE__, "expected two string members");
            }
        }
    }
    OK(!backends::json_object(R"({"credential_source":"text"})", "credential_source"));
    const auto empty_members = backends::json_string_members("{}");
    OK(empty_members.has_value() && empty_members->empty());
    OK(!backends::json_string_members(R"({"A":1})"));
    OK(!backends::json_string_members(R"({"A":"1")"));
}

// Time and range formatting

void test_time_and_range_helpers() {
    SECTION("credential time formatting");
    EQ(backends::iso8601_epoch("2035-01-02T03:04:05Z").value_or(-1), 2'051'319'845);
    EQ(backends::iso8601_epoch("2035-01-02T03:04:05.123456Z").value_or(-1), 2'051'319'845);
    // An offset is part of the time: these are the same instant.
    EQ(backends::iso8601_epoch("2035-01-02T05:04:05+02:00").value_or(-1), 2'051'319'845);
    EQ(backends::iso8601_epoch("2035-01-01T21:34:05.5-05:30").value_or(-1), 2'051'319'845);
    // The Unix epoch is a time like any other, not the failure.
    EQ(backends::iso8601_epoch("1970-01-01T00:00:00Z").value_or(-1), 0);

    OK(!backends::iso8601_epoch(""));
    OK(!backends::iso8601_epoch("not-a-date"));
    // The format has a literal 'T', so a space-separated timestamp is rejected.
    OK(!backends::iso8601_epoch("2035-01-02 03:04:05"));
    OK(!backends::iso8601_epoch("2035-01-02X03:04:05"));
    OK(!backends::iso8601_epoch("garbage-but-exactly-19c"));
    OK(!backends::iso8601_epoch("2035-01-02"));
    // Without a zone the instant is unknown.
    OK(!backends::iso8601_epoch("2035-01-02T03:04:05"));
    OK(!backends::iso8601_epoch("2035-01-02T03:04:05.Z"));
    OK(!backends::iso8601_epoch("2035-01-02T03:04:05Zz"));
    OK(!backends::iso8601_epoch("2035-01-02T03:04:05+2"));
    OK(!backends::iso8601_epoch("2035-02-30T03:04:05Z"));
    OK(!backends::iso8601_epoch("2035-01-02T24:00:00Z"));

    EQS(backends::rfc7231_date(1'440'938'160), "Sun, 30 Aug 2015 12:36:00 GMT");
    EQS(backends::rfc7231_date(1'796'040'000), "Mon, 30 Nov 2026 12:00:00 GMT");
    EQS(backends::date_utc(1'440'938'160, "%Y%m%dT%H%M%SZ"), "20150830T123600Z");
    EQS(backends::date_utc(1'440'938'160, "%Y%m%d"), "20150830");
    EQS(backends::date_utc(0, "%Y-%m-%dT%H:%M:%SZ"), "1970-01-01T00:00:00Z");

    EQS(backends::range_header(10, 20), "bytes=10-29");
    EQS(backends::range_header(0, 1), "bytes=0-0");
    EQS(backends::range_header(0, 4096), "bytes=0-4095");
    // Guards against a 32-bit truncation regression in the offset arithmetic.
    EQS(backends::range_header(4'294'967'296ull, 2), "bytes=4294967296-4294967297");
}

void test_date_under_host_locale() {
    SECTION("signed dates under a host locale");
    // Hosts such as R or QGIS call setlocale(LC_ALL, ""). The Date header is
    // signed, so a localised weekday or month makes the server reject it.
    const std::string saved = std::setlocale(LC_TIME, nullptr);
    const char* chosen = nullptr;
    for (const char* name : {"fr_FR.UTF-8", "fr_FR.utf8", "fr_FR", "de_DE.UTF-8", "de_DE.utf8",
                             "es_ES.UTF-8", "es_ES.utf8", "French_France.1252"}) {
        if (std::setlocale(LC_TIME, name) != nullptr) {
            chosen = name;
            break;
        }
    }
    if (chosen == nullptr) {
        std::printf("  skipped: no non-English LC_TIME locale is installed\n");
        return;
    }
    const std::string date = backends::rfc7231_date(1'796'040'000);
    std::setlocale(LC_TIME, saved.c_str());
    string_at(__LINE__, date, "Mon, 30 Nov 2026 12:00:00 GMT", chosen);
}

// read_ini

void test_ini_reader() {
    SECTION("credential ini reader");
    const TempTree tree("helpers_ini");
    const std::string missing = tree.absent("absent.ini");
    auto unopenable = backends::read_ini(missing, "AWS config");
    expect_error(__LINE__, unopenable, KARU_ERR_CREDENTIALS,
                 "AWS config: cannot open '" + missing + "'");

    // CRLF is deliberate: std::getline leaves the '\r' behind and trim() has to
    // remove it, or every value on a Windows-authored profile keeps a stray CR.
    const std::string full = tree.write("full.ini", "# leading comment\r\n"
                                                    "; another comment\r\n"
                                                    "\r\n"
                                                    "   [  default  ]   \r\n"
                                                    "   AWS_Access_Key_ID   =   AKIA_ONE   \r\n"
                                                    "aws_secret_access_key: sec:ret=value\r\n"
                                                    "region = us-east-1\r\n"
                                                    "region = eu-west-1\r\n"
                                                    "endpoint = https://a.test/?x=1&y=2\r\n"
                                                    "inline = value # not a comment\r\n"
                                                    "no_separator_line\r\n"
                                                    "[profile dev]\r\n"
                                                    "region=ap-south-1\r\n");
    auto parsed = backends::read_ini(full, "AWS config");
    OK(parsed.has_value());
    if (parsed) {
        EQ(parsed->size(), 2u);
        const auto section = parsed->find("default");
        OK(section != parsed->end());
        if (section != parsed->end()) {
            const backends::IniSection& values = section->second;
            EQ(values.size(), 5u);
            EQS(values.at("aws_access_key_id"), "AKIA_ONE");
            // The split is on the FIRST of "=:", and the remainder is verbatim.
            EQS(values.at("aws_secret_access_key"), "sec:ret=value");
            EQS(values.at("region"), "eu-west-1");
            EQS(values.at("endpoint"), "https://a.test/?x=1&y=2");
            // There is no inline comment stripping.
            EQS(values.at("inline"), "value # not a comment");
            OK(!values.contains("no_separator_line"));
        }
        const auto dev = parsed->find("profile dev");
        OK(dev != parsed->end());
        if (dev != parsed->end())
            EQS(dev->second.at("region"), "ap-south-1");
    }

    // Keys written above the first [section] header are silently dropped, and
    // "[]" resets the section name to empty rather than naming a section.
    const std::string stray = tree.write("stray.ini", "orphan = 1\n"
                                                      "[]\n"
                                                      "also_orphan = 2\n"
                                                      "[real]\n"
                                                      "kept = 3\n");
    auto strays = backends::read_ini(stray, "AWS config");
    OK(strays.has_value());
    if (strays) {
        EQ(strays->size(), 1u);
        const auto real = strays->find("real");
        OK(real != strays->end());
        if (real != strays->end())
            EQS(real->second.at("kept"), "3");
    }

    // A comment may follow a section name, and the keys of a section that is not
    // closed belong to nobody.
    const std::string commented = tree.write("commented.ini", "[prod]\nkey = prod\n"
                                                              "[dev]  # temporary\nkey = dev\n"
                                                              "[broken\nkey = broken\n");
    auto separate = backends::read_ini(commented, "AWS config");
    OK(separate.has_value());
    if (separate) {
        EQ(separate->size(), 2u);
        EQS((*separate)["prod"]["key"], "prod");
        EQS((*separate)["dev"]["key"], "dev");
    }

    const std::string empty = tree.write("empty.ini", "");
    auto nothing = backends::read_ini(empty, "AWS config");
    OK(nothing.has_value());
    if (nothing)
        OK(nothing->empty());
}

// copy_callback_credentials

std::string g_observed_path;
karu_credentials_kind g_observed_kind = KARU_CREDENTIALS_AWS;

karu_status filling_provider(void*, karu_credentials_kind kind, const char* canonical_path,
                             karu_credentials* out) {
    g_observed_path = canonical_path == nullptr ? "" : canonical_path;
    g_observed_kind = kind;
    out->access_key_id = "AK";
    out->secret_access_key = "SK";
    out->session_token = "ST";
    out->bearer_token = "BT";
    out->sas_token = "SAS";
    out->account_name = "acct";
    out->cache_prefix = "/vsis3/bucket";
    out->expires_at = 2'051'319'845;
    return KARU_OK;
}

karu_status silent_provider(void*, karu_credentials_kind, const char*, karu_credentials*) {
    return KARU_OK;
}

karu_status auth_failure_provider(void*, karu_credentials_kind, const char*, karu_credentials*) {
    return KARU_ERR_AUTH;
}

karu_status timeout_provider(void*, karu_credentials_kind, const char*, karu_credentials*) {
    return KARU_TIMEOUT;
}

karu_status drained_provider(void*, karu_credentials_kind, const char*, karu_credentials*) {
    return KARU_END;
}

// release stays null so ~CredentialCallback has nothing to call.
std::shared_ptr<CredentialCallback> wrap(karu_credentials_provider provider) {
    return std::make_shared<CredentialCallback>(provider, nullptr, nullptr);
}

void test_callback_credentials() {
    SECTION("custom credential provider results");
    g_observed_path.clear();
    auto filled = backends::copy_callback_credentials(wrap(filling_provider), KARU_CREDENTIALS_AWS,
                                                      "/vsis3/bucket/key");
    OK(filled.has_value());
    if (filled) {
        EQS(filled->access_key_id, "AK");
        EQS(filled->secret_access_key, "SK");
        EQS(filled->session_token, "ST");
        EQS(filled->bearer_token, "BT");
        EQS(filled->sas_token, "SAS");
        EQS(filled->account_name, "acct");
        EQS(filled->cache_prefix, "/vsis3/bucket");
        // region is never taken from the callback.
        EQS(filled->region, "");
        EQ(filled->expires_at, 2'051'319'845);
    }
    EQS(g_observed_path, "/vsis3/bucket/key");
    EQ(static_cast<int>(g_observed_kind), static_cast<int>(KARU_CREDENTIALS_AWS));

    // A callback that reports success without touching the struct leaves null
    // pointers behind; they must read as empty strings, never be dereferenced.
    auto silent = backends::copy_callback_credentials(wrap(silent_provider), KARU_CREDENTIALS_GCS,
                                                      "/vsigs/b/o");
    OK(silent.has_value());
    if (silent) {
        EQS(silent->access_key_id, "");
        EQS(silent->secret_access_key, "");
        EQS(silent->session_token, "");
        EQS(silent->bearer_token, "");
        EQS(silent->sas_token, "");
        EQS(silent->account_name, "");
        EQS(silent->cache_prefix, "");
        EQ(silent->expires_at, 0);
    }

    // A negative status is a real karu_status and is preserved verbatim.
    auto denied = backends::copy_callback_credentials(wrap(auth_failure_provider),
                                                      KARU_CREDENTIALS_GCS, "/vsigs/b/o");
    expect_error(__LINE__, denied, KARU_ERR_AUTH,
                 "custom credential provider returned not authorized");

    // A positive status is not an error code, so it is coerced.
    auto timed_out = backends::copy_callback_credentials(wrap(timeout_provider),
                                                         KARU_CREDENTIALS_AZURE, "/vsiaz/c/b");
    expect_error(__LINE__, timed_out, KARU_ERR_CREDENTIALS,
                 "custom credential provider returned timed out");
    auto drained = backends::copy_callback_credentials(wrap(drained_provider),
                                                       KARU_CREDENTIALS_AZURE, "/vsiaz/c/b");
    expect_error(__LINE__, drained, KARU_ERR_CREDENTIALS,
                 "custom credential provider returned batch drained");
}

// add_configured_headers

ConfigSnapshot headers_config(const char* value) {
    ConfigBuilder builder(false);
    if (value != nullptr)
        OK(builder.set("KARU_HTTP_HEADERS", value));
    return must_freeze(builder);
}

void test_configured_headers() {
    SECTION("KARU_HTTP_HEADERS validation");
    // The generated-header check runs before KARU_HTTP_HEADERS is even read, so
    // no option has to be set for these.
    const ConfigSnapshot bare = headers_config(nullptr);
    const std::vector<std::vector<Header>> invalid{
        {{"", "v"}}, {{"na:me", "v"}}, {{"name", "va\r\nlue"}}, {{"na\nme", "v"}}};
    for (const std::vector<Header>& seed : invalid) {
        std::vector<Header> generated = seed;
        auto rejected = backends::add_configured_headers(bare, "/vsis3/b/k", generated, true);
        expect_error(__LINE__, rejected, KARU_ERR_CONFIG, "a generated HTTP header is invalid");
    }

    for (const char* value : {"NoColonHere", ": novalue"}) {
        std::vector<Header> generated;
        auto rejected =
            backends::add_configured_headers(headers_config(value), "/vsis3/b/k", generated, true);
        expect_error(__LINE__, rejected, KARU_ERR_CONFIG,
                     "KARU_HTTP_HEADERS contains a malformed header");
    }
    {
        // The failure happens on the second line, after the first was already
        // appended: the caller's vector is left partially mutated.
        std::vector<Header> generated;
        auto rejected = backends::add_configured_headers(headers_config("Good: 1\nBadLine"),
                                                         "/vsis3/b/k", generated, true);
        expect_error(__LINE__, rejected, KARU_ERR_CONFIG,
                     "KARU_HTTP_HEADERS contains a malformed header");
        EQ(generated.size(), 1u);
    }

    SECTION("KARU_HTTP_HEADERS parsing");
    {
        std::vector<Header> parsed;
        auto added = backends::add_configured_headers(
            headers_config("X-One: 1\r\nX-Two:  two  \n\n\r\n  X-Three : 3\r\n"), "/vsis3/b/k",
            parsed, true);
        OK(added.has_value());
        EQ(parsed.size(), 3u);
        if (parsed.size() == 3) {
            EQS(parsed[0].first, "X-One");
            EQS(parsed[0].second, "1");
            EQS(parsed[1].first, "X-Two");
            EQS(parsed[1].second, "two");
            EQS(parsed[2].first, "X-Three");
            EQS(parsed[2].second, "3");
        }
    }
    // A run of newlines is skipped in one step, so the only way to produce an
    // empty trimmed line is a segment of spaces.
    for (const char* value : {"X-One: 1\n   ", "   \nX-One: 1", "X-Only: 1"}) {
        std::vector<Header> parsed;
        auto added =
            backends::add_configured_headers(headers_config(value), "/vsis3/b/k", parsed, true);
        OK(added.has_value());
        EQ(parsed.size(), 1u);
        if (parsed.size() == 1)
            EQS(parsed[0].second, "1");
    }
    {
        std::vector<Header> kept{{"X-Kept", "1"}};
        auto added = backends::add_configured_headers(bare, "/vsis3/b/k", kept, true);
        OK(added.has_value());
        EQ(kept.size(), 1u);
        if (kept.size() == 1) {
            EQS(kept[0].first, "X-Kept");
            EQS(kept[0].second, "1");
        }
    }

    SECTION("KARU_HTTP_HEADERS managed names");
    // The rejection message echoes the name as the user wrote it, trimmed but
    // not lowercased, even though the match is case-insensitive.
    struct Managed {
        const char* value;
        const char* rejected;
    };
    static constexpr Managed managed[]{{"Host: evil.test", "Host"},
                                       {"range: bytes=0-1", "range"},
                                       {"Authorization: Bearer x", "Authorization"},
                                       {"Date: now", "Date"},
                                       {"If-Match: \"e\"", "If-Match"},
                                       {"x-amz-acl: public", "x-amz-acl"},
                                       {"X-Goog-Meta-A: 1", "X-Goog-Meta-A"},
                                       {"x-ms-version: 2021", "x-ms-version"}};
    for (const Managed& entry : managed) {
        std::vector<Header> parsed;
        auto rejected = backends::add_configured_headers(headers_config(entry.value), "/vsis3/b/k",
                                                         parsed, true);
        expect_error(__LINE__, rejected, KARU_ERR_CONFIG,
                     std::string("KARU_HTTP_HEADERS cannot override Karu-managed header '") +
                         entry.rejected + "'");
    }
    {
        std::vector<Header> seeded{{"X-Dup", "1"}};
        auto rejected = backends::add_configured_headers(headers_config("x-dup: 2"), "/vsis3/b/k",
                                                         seeded, true);
        expect_error(__LINE__, rejected, KARU_ERR_CONFIG,
                     "KARU_HTTP_HEADERS cannot override Karu-managed header 'x-dup'");
    }
    {
        // Without request signing there is nothing to protect, so the signed
        // header set opens up - but Host and Range stay managed regardless.
        std::vector<Header> parsed;
        auto added = backends::add_configured_headers(
            headers_config("Authorization: Bearer x\nx-amz-acl: private\nDate: d\nIf-Match: e"),
            "/vsicurl/http://a.test/o", parsed, false);
        OK(added.has_value());
        EQ(parsed.size(), 4u);
        if (parsed.size() == 4) {
            EQS(parsed[0].first, "Authorization");
            EQS(parsed[3].first, "If-Match");
        }

        std::vector<Header> hosted;
        auto rejected = backends::add_configured_headers(headers_config("Host: x"),
                                                         "/vsicurl/http://a.test/o", hosted, false);
        expect_error(__LINE__, rejected, KARU_ERR_CONFIG,
                     "KARU_HTTP_HEADERS cannot override Karu-managed header 'Host'");
    }
}

// credential_request: the cases that need no server

void test_credential_request_offline() {
    SECTION("credential request validation");
    // Nothing here should reach the network, but an ambient proxy would still
    // have curl open a socket to it, so the guard stays on for the whole case.
    const DirectTransport direct;
    // The header check precedes every curl option, so no socket is opened even
    // though the URL names a port.
    const std::vector<std::vector<Header>> invalid{
        {{"", "v"}}, {{"na:me", "v"}}, {{"name", "va\r\nlue"}}, {{"na\rme", "v"}}};
    for (const std::vector<Header>& seed : invalid) {
        auto rejected =
            backends::credential_request("GET", "http://127.0.0.1:1/x", "", seed, 5, {});
        expect_error(__LINE__, rejected, KARU_ERR_CREDENTIALS, "credential header is invalid");
    }

    // Protocols other than http and https fail locally. The file URL names a path
    // that cannot exist, so a regression could never read a real file.
    for (const char* url : {"file:///karu-no-such-file-6f2a", "ftp://127.0.0.1/x"}) {
        auto rejected = backends::credential_request("GET", url, "", {}, 5, {});
        expect_error_prefix(__LINE__, rejected, KARU_ERR_CREDENTIALS, "credential endpoint: ");
    }

    // "http://" has no host, so curl fails URL parsing before resolving.
    auto malformed = backends::credential_request("GET", "http://", "", {}, 5, {});
    expect_error_prefix(__LINE__, malformed, KARU_ERR_CREDENTIALS, "credential endpoint: ");

    // A libcurl built without HTTP/2 rejects these at setopt time and says
    // "credential endpoint setup: " instead.
    for (const HttpVersion version : {HttpVersion::Http2Tls, HttpVersion::Http2PriorKnowledge}) {
        HttpRequestOptions options;
        options.version = version;
        auto rejected = backends::credential_request("GET", "http://", "", {}, 5, options);
        expect_error_prefix(__LINE__, rejected, KARU_ERR_CREDENTIALS, "credential endpoint");
    }

    // No connection-refused case: a port that drops rather than resets costs a
    // full CONNECTTIMEOUT second.

    // oauth_token forwards a transport failure verbatim rather than reshaping
    // it into its own "returned HTTP" wording.
    auto forwarded = backends::oauth_token("test token request", "http://", "x=1", {}, {});
    expect_error_prefix(__LINE__, forwarded, KARU_ERR_CREDENTIALS,
                        "test token request: credential endpoint: ");
}

// credential_request against the loopback fixture

void test_credential_request_transport() {
    SECTION("credential request transport");
    const DirectTransport direct;
    const TempTree tree("helpers_transport");

    reset_fixture_requests(__LINE__);
    HttpRequestOptions options;
    options.version = HttpVersion::Automatic;
    options.user_agent = "karu-test/1";
    // An http:// URL never consults the CA bundle, so the path need not exist.
    options.ca_bundle = tree.absent("not-a-real-ca.pem");
    const std::vector<Header> extra{{"X-Karu-Test", "abc"}};
    auto fetched =
        backends::credential_request("GET", fixture_url("/oauth/ok"), "", extra, 5, options);
    OK(fetched.has_value());
    if (fetched) {
        EQ(fetched->status, 200);
        expect_text(__LINE__, backends::json_string(fetched->body, "access_token"),
                    "oauth-access-token");
    }
    const std::string sent = last_request("/oauth/ok");
    EQS(request_field(sent, "method"), "GET");
    EQS(request_field(sent, "x-karu-test"), "abc");
    EQS(request_field(sent, "user-agent"), "karu-test/1");

    // CURLOPT_CAPATH is not supported by every TLS backend (Schannel rejects it
    // outright), so both outcomes are legitimate here.
    HttpRequestOptions with_ca_path;
    with_ca_path.ca_path = tree.root();
    auto ca_path_result =
        backends::credential_request("GET", fixture_url("/oauth/ok"), "", {}, 5, with_ca_path);
    if (ca_path_result)
        EQ(ca_path_result->status, 200);
    else
        expect_error_prefix(__LINE__, ca_path_result, KARU_ERR_CREDENTIALS,
                            "credential endpoint setup: ");

    // credential_request deliberately does not interpret the status; only
    // oauth_token does. A 403 is a successful transfer.
    auto forbidden = backends::credential_request("GET", fixture_url("/status/403"), "", {}, 5, {});
    OK(forbidden.has_value());
    if (forbidden) {
        EQ(forbidden->status, 403);
        EQS(forbidden->body, "status fixture");
    }

    // A temporary method string guards the copy kept for CURLOPT_CUSTOMREQUEST.
    reset_fixture_requests(__LINE__);
    auto put = backends::credential_request(std::string("PUT"), fixture_url("/oauth/ok"),
                                            "payload-123", {}, 5, {});
    OK(put.has_value());
    if (put)
        EQ(put->status, 200);
    const std::string put_log = last_request("/oauth/ok");
    EQS(request_field(put_log, "method"), "PUT");
    EQS(request_field(put_log, "body"), "payload-123");

    // The same custom-method path with an empty body never sets POSTFIELDS.
    reset_fixture_requests(__LINE__);
    auto bodiless = backends::credential_request("PUT", fixture_url("/oauth/ok"), "", {}, 5, {});
    OK(bodiless.has_value());
    if (bodiless)
        EQ(bodiless->status, 200);
    const std::string bodiless_log = last_request("/oauth/ok");
    EQS(request_field(bodiless_log, "method"), "PUT");
    EQS(request_field(bodiless_log, "body"), "");
}

void test_credential_request_proxy() {
    SECTION("credential request proxy options");
    // A .invalid host can never resolve, so this only succeeds if CURLOPT_PROXY
    // is really applied and curl sends the absolute-form request line.
    const ProxiedTransport proxied;
    HttpRequestOptions options;
    options.proxy = fixture_url("");
    options.proxy_user_password = "user:pass";
    auto proxied_fetch = backends::credential_request("GET", "http://credentials.invalid/oauth/ok",
                                                      "", {}, 5, options);
    OK(proxied_fetch.has_value());
    if (proxied_fetch) {
        EQ(proxied_fetch->status, 200);
        expect_text(__LINE__, backends::json_string(proxied_fetch->body, "access_token"),
                    "oauth-access-token");
    }

    // The service of this machine gets the request itself, whatever proxy is
    // configured or in the environment. Nothing listens on port 9.
    options.proxy = "http://127.0.0.1:9";
    const ScopedEnvironment environment{"http_proxy", "http://127.0.0.1:9"};
    auto direct_fetch =
        backends::credential_request("GET", fixture_url("/oauth/ok"), "", {}, 5, options);
    OK(direct_fetch.has_value() && direct_fetch->status == 200);
    options.proxy.clear();
    direct_fetch =
        backends::credential_request("GET", fixture_url("/oauth/ok"), "", {}, 5, options);
    OK(direct_fetch.has_value() && direct_fetch->status == 200);
}

void test_local_hosts() {
    SECTION("credential services of this machine");
    for (const char* authority :
         {"localhost", "LocalHost:80", "127.0.0.1:8080", "127.1.2.3", "169.254.169.254",
          "169.254.170.2:80", "[::1]", "[::1]:80", "[fe80::1]", "[febf::1]", "[fd00:ec2::254]",
          "metadata.google.internal"}) {
        if (!backends::is_local_host(backends::authority_host(authority)))
            fail(__LINE__, std::string(authority) + " is a service of this machine");
    }
    for (const char* authority :
         {"", "example.com", "127.0.0.1.example.com", "169.254.169.254.nip.io", "10.0.0.1",
          "sts.amazonaws.com:443", "[2001:db8::1]", "[fec0::1]", "[fe8::1]", "[::1]x", "[::1"}) {
        if (backends::is_local_host(backends::authority_host(authority)))
            fail(__LINE__, std::string(authority) + " is not a service of this machine");
    }
}

void test_credential_request_retry() {
    SECTION("credential request retry");
    // A busy token service is asked again, a refusal is final.
    reset_fixture_requests(__LINE__);
    auto recovered = backends::credential_request("GET", fixture_url("/busy/once"), "", {}, 5, {});
    OK(recovered.has_value() && recovered->status == 200);
    if (recovered)
        EQS(recovered->body, "ready");
    EQ(count_requests("/busy/once"), 2);
    auto busy = backends::credential_request("GET", fixture_url("/status/503"), "", {}, 5, {});
    OK(busy.has_value() && busy->status == 503);
    EQ(count_requests("/status/503"), 3);
    auto refused = backends::credential_request("GET", fixture_url("/status/403"), "", {}, 5, {});
    OK(refused.has_value() && refused->status == 403);
    EQ(count_requests("/status/403"), 1);
}

// oauth_token

void test_oauth_token() {
    SECTION("oauth token exchange");
    const DirectTransport direct;

    reset_fixture_requests(__LINE__);
    const std::int64_t before = now_seconds();
    auto token = backends::oauth_token("test token request", fixture_url("/oauth/ok"),
                                       "grant_type=client_credentials&scope=a+b",
                                       {{"X-Karu-Extra", "yes"}}, {});
    const std::int64_t after = now_seconds();
    OK(token.has_value());
    if (token) {
        EQS(token->bearer_token, "oauth-access-token");
        expect_expiry(__LINE__, token->expires_at, before, after, 3600);
        EQS(token->access_key_id, "");
        EQS(token->secret_access_key, "");
        EQS(token->session_token, "");
        EQS(token->sas_token, "");
        EQS(token->account_name, "");
        EQS(token->region, "");
        EQS(token->cache_prefix, "");
    }
    const std::string sent = last_request("/oauth/ok");
    EQS(request_field(sent, "method"), "POST");
    EQS(request_field(sent, "body"), "grant_type=client_credentials&scope=a+b");
    EQS(request_field(sent, "content-type"), "application/x-www-form-urlencoded");
    EQS(request_field(sent, "x-karu-extra"), "yes");

    // The 60 second floor keeps the credential cache from re-fetching a
    // very short token on every single request.
    const std::int64_t short_before = now_seconds();
    auto short_token =
        backends::oauth_token("test token request", fixture_url("/oauth/short"), "x=1", {}, {});
    const std::int64_t short_after = now_seconds();
    OK(short_token.has_value());
    if (short_token) {
        EQS(short_token->bearer_token, "short-lived-token");
        expect_expiry(__LINE__, short_token->expires_at, short_before, short_after, 60);
    }

    // No expires_in falls back to one hour. This GCS metadata route answers any
    // method and is the only one that omits the field.
    const std::int64_t default_before = now_seconds();
    auto defaulted = backends::oauth_token(
        "test token request", fixture_url("/gcs/metadata/no-expires-in"), "x=1", {}, {});
    const std::int64_t default_after = now_seconds();
    OK(defaulted.has_value());
    if (defaulted) {
        EQS(defaulted->bearer_token, "gce-metadata-token");
        expect_expiry(__LINE__, defaulted->expires_at, default_before, default_after, 3600);
    }

    // A lifetime past INT64_MAX - now would overflow, and a negative one would
    // expire the token before its first use. Both are clamped to [60, 86400].
    for (const auto& [route, lifetime] :
         {std::pair{"/oauth/huge-expiry", 86400}, std::pair{"/oauth/negative-expiry", 60}}) {
        const std::int64_t hostile_before = now_seconds();
        auto hostile =
            backends::oauth_token("test token request", fixture_url(route), "x=1", {}, {});
        const std::int64_t hostile_after = now_seconds();
        OK(hostile.has_value());
        if (hostile)
            expect_expiry(__LINE__, hostile->expires_at, hostile_before, hostile_after, lifetime);
    }

    auto no_token =
        backends::oauth_token("test token request", fixture_url("/oauth/no-token"), "x=1", {}, {});
    expect_error(__LINE__, no_token, KARU_ERR_CREDENTIALS,
                 "test token request response has no access_token");
    // A response that is not JSON at all reads the same way.
    auto not_json =
        backends::oauth_token("test token request", fixture_url("/status/200"), "x=1", {}, {});
    expect_error(__LINE__, not_json, KARU_ERR_CREDENTIALS,
                 "test token request response has no access_token");

    // The server's error code is the useful part of a refusal; a body that is
    // not an error document adds nothing.
    auto denied =
        backends::oauth_token("test token request", fixture_url("/oauth/denied"), "x=1", {}, {});
    expect_error(__LINE__, denied, KARU_ERR_CREDENTIALS,
                 "test token request returned HTTP 400: invalid_grant");
    auto broken =
        backends::oauth_token("test token request", fixture_url("/status/500"), "x=1", {}, {});
    expect_error(__LINE__, broken, KARU_ERR_CREDENTIALS, "test token request returned HTTP 500");
    // Credential endpoints are never redirect-followed. Unlike /status/302,
    // /redirect/ipv6 sends a real Location, so following it would fail here.
    auto redirected =
        backends::oauth_token("test token request", fixture_url("/redirect/ipv6"), "x=1", {}, {});
    expect_error(__LINE__, redirected, KARU_ERR_CREDENTIALS,
                 "test token request returned HTTP 302");
}

// read_aws_profile

backends::AwsProfile must_read_profile(int line, const ConfigSnapshot& config,
                                       std::string_view profile) {
    auto result = backends::read_aws_profile(config, "/vsis3/b/k", profile, "AWS_CONFIG_FILE",
                                             "AWS_SHARED_CREDENTIALS_FILE", "AWS");
    if (!result) {
        fail(line, "read_aws_profile failed: " + result.error().message);
        return {};
    }
    ok_at(line, true, "read_aws_profile");
    return std::move(*result);
}

void test_aws_profile_reader() {
    SECTION("AWS profile discovery");
    // ConfigBuilder(false) leaves the home directory empty, so the developer's
    // real ~/.aws is never opened.
    const ConfigSnapshot bare = must_freeze(ConfigBuilder(false));
    EQS(bare.default_aws_path("config"), "");
    const backends::AwsProfile nothing = must_read_profile(__LINE__, bare, "default");
    OK(!nothing.found);
    OK(nothing.values.empty());

    EQS(nothing.value("region"), "");

    const TempTree tree("helpers_profile");
    const std::string config_file = tree.write("config", "[default]\n"
                                                         "region = us-east-1\n"
                                                         "[profile dev]\n"
                                                         "region = eu-west-1\n"
                                                         "aws_access_key_id = AKIA_CFG\n");
    ConfigBuilder config_only(false);
    OK(config_only.set("AWS_CONFIG_FILE", config_file.c_str()));
    const ConfigSnapshot config_snapshot = must_freeze(config_only);

    // The config file names a non-default profile as "profile NAME"...
    const backends::AwsProfile dev = must_read_profile(__LINE__, config_snapshot, "dev");
    OK(dev.found);
    EQS(dev.value("region"), "eu-west-1");
    EQS(dev.value("aws_access_key_id"), "AKIA_CFG");
    // ...but "default" is spelled bare.
    const backends::AwsProfile fallback = must_read_profile(__LINE__, config_snapshot, "default");
    OK(fallback.found);
    EQS(fallback.value("region"), "us-east-1");
    const backends::AwsProfile absent = must_read_profile(__LINE__, config_snapshot, "missing");
    OK(!absent.found);
    OK(absent.values.empty());
    // The map is keyed on the lowercased name read_ini produces, which is why
    // every call site passes a lowercase literal.
    EQS(dev.value("Region"), "");

    // The shared credentials file uses the bare profile name, never "profile NAME".
    const std::string credentials_file =
        tree.write("credentials", "[dev]\n"
                                  "aws_access_key_id = AKIA_CRED\n"
                                  "aws_secret_access_key = SECRET_CRED\n");
    ConfigBuilder credentials_only(false);
    OK(credentials_only.set("AWS_SHARED_CREDENTIALS_FILE", credentials_file.c_str()));
    const backends::AwsProfile shared =
        must_read_profile(__LINE__, must_freeze(credentials_only), "dev");
    OK(shared.found);
    EQS(shared.value("aws_access_key_id"), "AKIA_CRED");
    EQS(shared.value("aws_secret_access_key"), "SECRET_CRED");

    const std::string prefixed = tree.write("prefixed", "[profile dev]\n"
                                                        "aws_access_key_id = AKIA_WRONG\n");
    ConfigBuilder prefixed_builder(false);
    OK(prefixed_builder.set("AWS_SHARED_CREDENTIALS_FILE", prefixed.c_str()));
    const backends::AwsProfile not_found =
        must_read_profile(__LINE__, must_freeze(prefixed_builder), "dev");
    OK(!not_found.found);

    // Both files, merged: the credentials file wins, and config-only settings survive.
    const std::string merge_config =
        tree.write("merge-config", "[profile dev]\n"
                                   "region = eu-west-1\n"
                                   "aws_access_key_id = FROM_CONFIG\n"
                                   "aws_secret_access_key = from-config\n"
                                   "aws_session_token = from-config\n"
                                   "credential_process = from-config\n");
    const std::string merge_credentials =
        tree.write("merge-credentials", "[dev]\n"
                                        "aws_access_key_id = FROM_CREDENTIALS\n"
                                        "aws_secret_access_key = from-credentials\n");
    ConfigBuilder merged(false);
    OK(merged.set("AWS_CONFIG_FILE", merge_config.c_str()));
    OK(merged.set("AWS_SHARED_CREDENTIALS_FILE", merge_credentials.c_str()));
    const backends::AwsProfile combined = must_read_profile(__LINE__, must_freeze(merged), "dev");
    OK(combined.found);
    EQ(combined.values.size(), 4u);
    EQS(combined.value("aws_access_key_id"), "FROM_CREDENTIALS");
    EQS(combined.value("aws_secret_access_key"), "from-credentials");
    // The token of the other keys would make every signature invalid.
    EQS(combined.value("aws_session_token"), "");
    OK(combined.shared_keys);
    EQS(combined.value("region"), "eu-west-1");
    EQS(combined.value("credential_process"), "from-config");
}

void test_aws_profile_path_scope() {
    SECTION("AWS profile path-specific options");
    // read_aws_profile takes a path, and both option lookups have to honour the
    // path layer - the longest matching prefix wins over the client-wide value.
    const TempTree tree("helpers_profile_scope");
    const std::string wide = tree.write("wide", "[default]\nregion = us-east-1\n");
    const std::string scoped = tree.write("scoped", "[default]\nregion = eu-west-1\n");
    ConfigBuilder builder(false);
    OK(builder.set("AWS_CONFIG_FILE", wide.c_str()));
    OK(builder.set_path("/vsis3/bucket", "AWS_CONFIG_FILE", scoped.c_str()));
    const ConfigSnapshot config = must_freeze(builder);

    auto inside =
        backends::read_aws_profile(config, "/vsis3/bucket/key", "default", "AWS_CONFIG_FILE",
                                   "AWS_SHARED_CREDENTIALS_FILE", "AWS");
    OK(inside.has_value());
    if (inside) {
        OK(inside->found);
        EQS(inside->value("region"), "eu-west-1");
    }
    auto outside =
        backends::read_aws_profile(config, "/vsis3/other/key", "default", "AWS_CONFIG_FILE",
                                   "AWS_SHARED_CREDENTIALS_FILE", "AWS");
    OK(outside.has_value());
    if (outside) {
        OK(outside->found);
        EQS(outside->value("region"), "us-east-1");
    }
}

void test_aws_profile_errors() {
    SECTION("AWS profile errors");
    const TempTree tree("helpers_profile_errors");

    // An unset option with a missing default is fine; an explicitly named file
    // that does not exist is an error.
    const std::string missing_config = tree.absent("no-such-config");
    ConfigBuilder named(false);
    OK(named.set("AWS_CONFIG_FILE", missing_config.c_str()));
    auto missing =
        backends::read_aws_profile(must_freeze(named), "/vsis3/b/k", "default", "AWS_CONFIG_FILE",
                                   "AWS_SHARED_CREDENTIALS_FILE", "AWS");
    expect_error(__LINE__, missing, KARU_ERR_CREDENTIALS,
                 "AWS config file does not exist: '" + missing_config + "'");

    // The label is threaded through every message, which is what lets Source
    // Cooperative reuse the reader with its own option namespace.
    ConfigBuilder source(false);
    OK(source.set("SOURCE_CONFIG_FILE", missing_config.c_str()));
    auto source_missing = backends::read_aws_profile(must_freeze(source), "/vsisource/b/k",
                                                     "default", "SOURCE_CONFIG_FILE",
                                                     "SOURCE_SHARED_CREDENTIALS_FILE", "Source");
    expect_error(__LINE__, source_missing, KARU_ERR_CREDENTIALS,
                 "Source config file does not exist: '" + missing_config + "'");

    // Reached only after the config file was read, so it pins the ordering too.
    const std::string good_config = tree.write("config", "[default]\nregion = us-east-1\n");
    const std::string missing_credentials = tree.absent("no-such-credentials");
    ConfigBuilder half(false);
    OK(half.set("AWS_CONFIG_FILE", good_config.c_str()));
    OK(half.set("AWS_SHARED_CREDENTIALS_FILE", missing_credentials.c_str()));
    auto half_missing =
        backends::read_aws_profile(must_freeze(half), "/vsis3/b/k", "default", "AWS_CONFIG_FILE",
                                   "AWS_SHARED_CREDENTIALS_FILE", "AWS");
    expect_error(__LINE__, half_missing, KARU_ERR_CREDENTIALS,
                 "AWS shared credentials file does not exist: '" + missing_credentials + "'");

    // An oversized AWS_CONFIG_FILE fails the first path_exists...
    const std::string oversized_path(5000, 'x');
    ConfigBuilder uninspectable_config(false);
    OK(uninspectable_config.set("AWS_CONFIG_FILE", oversized_path.c_str()));
    auto uninspectable_config_result =
        backends::read_aws_profile(must_freeze(uninspectable_config), "/vsis3/b/k", "default",
                                   "AWS_CONFIG_FILE", "AWS_SHARED_CREDENTIALS_FILE", "AWS");
    OK(!uninspectable_config_result.has_value());
    if (!uninspectable_config_result)
        EQ(uninspectable_config_result.error().status, KARU_ERR_CREDENTIALS);
#ifndef _WIN32
    expect_error_prefix(__LINE__, uninspectable_config_result, KARU_ERR_CREDENTIALS,
                        "AWS config file: cannot inspect '");
#endif

    // ...and with AWS_CONFIG_FILE unset, the second one inspects the oversized path.
    ConfigBuilder uninspectable(false);
    OK(uninspectable.set("AWS_SHARED_CREDENTIALS_FILE", oversized_path.c_str()));
    auto uninspectable_result =
        backends::read_aws_profile(must_freeze(uninspectable), "/vsis3/b/k", "default",
                                   "AWS_CONFIG_FILE", "AWS_SHARED_CREDENTIALS_FILE", "AWS");
    OK(!uninspectable_result.has_value());
    if (!uninspectable_result)
        EQ(uninspectable_result.error().status, KARU_ERR_CREDENTIALS);
#ifndef _WIN32
    expect_error_prefix(__LINE__, uninspectable_result, KARU_ERR_CREDENTIALS,
                        "AWS shared credentials file: cannot inspect '");
#endif

    // An oversized file is the only fixture that fails to read identically on
    // all three platforms: a directory succeeds on macOS, sets badbit on Linux
    // and fails to open on Windows.
    const std::string oversized = "[default]\n" + std::string(1'100'000, 'a');
    const std::string big_config = tree.write("big-config", oversized);
    ConfigBuilder huge_config(false);
    OK(huge_config.set("AWS_CONFIG_FILE", big_config.c_str()));
    auto unreadable_config =
        backends::read_aws_profile(must_freeze(huge_config), "/vsis3/b/k", "default",
                                   "AWS_CONFIG_FILE", "AWS_SHARED_CREDENTIALS_FILE", "AWS");
    expect_error(__LINE__, unreadable_config, KARU_ERR_CREDENTIALS,
                 "AWS config: file exceeds 1 MiB");

    const std::string big_credentials = tree.write("big-credentials", oversized);
    ConfigBuilder huge_credentials(false);
    OK(huge_credentials.set("AWS_CONFIG_FILE", good_config.c_str()));
    OK(huge_credentials.set("AWS_SHARED_CREDENTIALS_FILE", big_credentials.c_str()));
    auto unreadable_credentials =
        backends::read_aws_profile(must_freeze(huge_credentials), "/vsis3/b/k", "default",
                                   "AWS_CONFIG_FILE", "AWS_SHARED_CREDENTIALS_FILE", "AWS");
    expect_error(__LINE__, unreadable_credentials, KARU_ERR_CREDENTIALS,
                 "AWS shared credentials: file exceeds 1 MiB");
}

// aws_json_credentials and credentials_from_aws_profile

void test_aws_json_credentials() {
    SECTION("AWS credential documents");
    const ProviderCredentials full = backends::aws_json_credentials(
        R"({"Version":1,"AccessKeyId":"AKIA1","SecretAccessKey":"SEC","Token":"TOK",)"
        R"("Expiration":"2035-01-02T03:04:05Z"})");
    EQS(full.access_key_id, "AKIA1");
    EQS(full.secret_access_key, "SEC");
    EQS(full.session_token, "TOK");
    EQ(full.expires_at, 2'051'319'845);
    // This function never sets a region; the caller supplies it.
    EQS(full.region, "");
    EQS(full.bearer_token, "");
    EQS(full.sas_token, "");
    EQS(full.account_name, "");

    const ProviderCredentials fallback =
        backends::aws_json_credentials(R"({"AccessKeyId":"A","SecretAccessKey":"S",)"
                                       R"("SessionToken":"ST"})");
    EQS(fallback.session_token, "ST");
    // Token wins when both spellings are present.
    const ProviderCredentials both =
        backends::aws_json_credentials(R"({"Token":"T","SessionToken":"ST"})");
    EQS(both.session_token, "T");

    for (const char* document : {"", "not json"}) {
        const ProviderCredentials nothing = backends::aws_json_credentials(document);
        EQS(nothing.access_key_id, "");
        EQS(nothing.secret_access_key, "");
        EQS(nothing.session_token, "");
        EQ(nothing.expires_at, 0);
    }
    // The parser reads a missing and an unparsable Expiration alike; the
    // credential_process loader tells them apart.
    const ProviderCredentials bad_expiry = backends::aws_json_credentials(
        R"({"AccessKeyId":"A","SecretAccessKey":"S","Expiration":"garbage"})");
    EQ(bad_expiry.expires_at, 0);
    const ProviderCredentials no_expiry =
        backends::aws_json_credentials(R"({"AccessKeyId":"A","SecretAccessKey":"S"})");
    EQ(no_expiry.expires_at, 0);
}

backends::AwsProfile profile_with(std::string_view name, std::string value) {
    backends::AwsProfile profile;
    profile.found = true;
    profile.values.emplace(std::string(name), std::move(value));
    return profile;
}

void test_credentials_from_profile() {
    SECTION("AWS profile credentials");
    auto sso =
        backends::credentials_from_aws_profile(profile_with("sso_session", "my-sso"), "AWS", 5);
    expect_error(__LINE__, sso, KARU_ERR_CREDENTIALS,
                 "AWS IAM Identity Center profiles require a custom credential provider");

    // The SSO rejection wins over otherwise usable static keys, and the label
    // is threaded through.
    backends::AwsProfile start_url = profile_with("sso_start_url", "https://d-1.awsapps.com/start");
    start_url.values.emplace("aws_access_key_id", "A");
    start_url.values.emplace("aws_secret_access_key", "S");
    auto started = backends::credentials_from_aws_profile(start_url, "Source", 5);
    expect_error(__LINE__, started, KARU_ERR_CREDENTIALS,
                 "Source IAM Identity Center profiles require a custom credential provider");

    const std::pair<const char*, const char*> assume_role[]{
        {"role_arn", "arn:aws:iam::1:role/r"},
        {"source_profile", "base"},
        {"web_identity_token_file", "/tmp/token"}};
    for (const auto& [key, value] : assume_role) {
        auto rejected = backends::credentials_from_aws_profile(profile_with(key, value), "AWS", 5);
        expect_error(__LINE__, rejected, KARU_ERR_CREDENTIALS,
                     "AWS AssumeRole profiles require a custom credential provider");
    }

    backends::AwsProfile keys = profile_with("aws_access_key_id", "AKIA_X");
    keys.values.emplace("aws_secret_access_key", "SEC_X");
    keys.values.emplace("aws_session_token", "TOK_X");
    keys.values.emplace("region", "ap-south-1");
    auto statics = backends::credentials_from_aws_profile(keys, "AWS", 5);
    OK(statics.has_value());
    if (statics) {
        EQS(statics->access_key_id, "AKIA_X");
        EQS(statics->secret_access_key, "SEC_X");
        EQS(statics->session_token, "TOK_X");
        EQS(statics->region, "ap-south-1");
        EQS(statics->bearer_token, "");
        EQ(statics->expires_at, 0);
    }

    // A profile with no keys at all is a SUCCESS with empty credentials. It is
    // the caller that turns that into "did not provide credentials".
    auto regional =
        backends::credentials_from_aws_profile(profile_with("region", "us-east-1"), "AWS", 5);
    OK(regional.has_value());
    if (regional) {
        EQS(regional->access_key_id, "");
        EQS(regional->secret_access_key, "");
        EQS(regional->region, "us-east-1");
    }

    for (const char* key : {"aws_access_key_id", "aws_secret_access_key"}) {
        auto lonely = backends::credentials_from_aws_profile(profile_with(key, "VALUE"), "AWS", 5);
        expect_error(__LINE__, lonely, KARU_ERR_CREDENTIALS,
                     "AWS profile access key and secret must be set together");
    }
}

void test_credential_process() {
    SECTION("AWS credential_process");
    // Sanitized binaries can take several seconds to start on a busy runner.
    // Only the dedicated hang case below is meant to exercise a short timeout.
    constexpr long helper_timeout = 15;
    // The helper is this test binary re-invoked through the platform shell,
    // which is the only spelling that behaves the same under sh and cmd.exe.
    backends::AwsProfile helper =
        profile_with("credential_process", credential_process_command("ok"));
    helper.values.emplace("region", "sa-east-1");
    const std::int64_t before = now_seconds();
    auto produced = backends::credentials_from_aws_profile(helper, "AWS", helper_timeout);
    OK(produced.has_value());
    if (produced) {
        EQS(produced->access_key_id, "AKIAHELPER");
        EQS(produced->secret_access_key, "helper-secret");
        EQS(produced->session_token, "helper-token");
        // The region comes from the profile, never from the helper's document.
        EQS(produced->region, "sa-east-1");
        OK(produced->expires_at > before);
    }

    // A missing secret, then output that is not a credential document at all.
    // "echo hello" reads the same under sh and cmd.exe.
    auto incomplete = backends::credentials_from_aws_profile(
        profile_with("credential_process", credential_process_command("incomplete")), "AWS",
        helper_timeout);
    expect_error(__LINE__, incomplete, KARU_ERR_CREDENTIALS,
                 "AWS credential_process response is incomplete");

    auto bad_expiration = backends::credentials_from_aws_profile(
        profile_with("credential_process", credential_process_command("bad-expiration")), "AWS",
        helper_timeout);
    expect_error(__LINE__, bad_expiration, KARU_ERR_CREDENTIALS,
                 "AWS credential_process Expiration is not an ISO 8601 time");

    auto long_term = backends::credentials_from_aws_profile(
        profile_with("credential_process", credential_process_command("long-term")), "AWS",
        helper_timeout);
    OK(long_term.has_value());
    if (long_term)
        EQ(long_term->expires_at, 0);

    auto not_a_document = backends::credentials_from_aws_profile(
        profile_with("credential_process", "echo hello"), "AWS", helper_timeout);
    expect_error(__LINE__, not_a_document, KARU_ERR_CREDENTIALS,
                 "AWS credential_process response is incomplete");

    auto failed = backends::credentials_from_aws_profile(
        profile_with("credential_process", credential_process_command("fail")), "AWS",
        helper_timeout);
    expect_error(__LINE__, failed, KARU_ERR_CREDENTIALS,
                 "AWS credential_process exited with status 3");

    // A helper that cannot be executed is reported by the shell as an exit
    // code, not as a spawn failure: sh says 127, cmd.exe says 9009 or 1.
    const TempTree tree("helpers_process");
    auto not_found = backends::credentials_from_aws_profile(
        profile_with("credential_process", "\"" + tree.absent("karu-no-such-helper") + "\""), "AWS",
        helper_timeout);
    expect_error_prefix(__LINE__, not_found, KARU_ERR_CREDENTIALS,
                        "AWS credential_process exited with status ");

    auto flooded = backends::credentials_from_aws_profile(
        profile_with("credential_process", credential_process_command("flood")), "AWS",
        helper_timeout);
    expect_error(__LINE__, flooded, KARU_ERR_CREDENTIALS,
                 "AWS credential_process returned more than 1 MiB");

    // os::run_command rejects a command containing a NUL before creating any
    // process, which is the only way to reach the "could not start" branch.
    auto unstartable = backends::credentials_from_aws_profile(
        profile_with("credential_process", std::string("echo a\0b", 8)), "AWS", 5);
    expect_error_prefix(__LINE__, unstartable, KARU_ERR_CREDENTIALS,
                        "AWS credential_process could not start: ");

    // The helper sleeps 30 s against a 1 s deadline, so this returns only if the
    // kill path works.
    const auto started = std::chrono::steady_clock::now();
    auto timed_out = backends::credentials_from_aws_profile(
        profile_with("credential_process", credential_process_command("hang")), "AWS", 1);
    const auto elapsed = std::chrono::steady_clock::now() - started;
    expect_error(__LINE__, timed_out, KARU_TIMEOUT,
                 "AWS credential_process exceeded the request timeout");
    OK(elapsed < std::chrono::seconds(3));
}

} // namespace

void test_credential_helpers() {
    test_file_helpers();
    test_json_scanner();
    test_time_and_range_helpers();
    test_date_under_host_locale();
    test_ini_reader();
    test_callback_credentials();
    test_configured_headers();
    test_credential_request_offline();
    test_credential_request_transport();
    test_credential_request_proxy();
    test_local_hosts();
    test_credential_request_retry();
    test_oauth_token();
    test_aws_profile_reader();
    test_aws_profile_path_scope();
    test_aws_profile_errors();
    test_aws_json_credentials();
    test_credentials_from_profile();
    test_credential_process();
}

} // namespace karu::test
