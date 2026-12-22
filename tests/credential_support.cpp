#include "credential_support.hpp"

#include "backends/credentials.hpp"
#include "platform.hpp"
#include "test_support.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <memory>
#include <openssl/bio.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <string>
#include <thread>
#include <vector>

namespace karu::test {
namespace {

int g_fixture_port = 0;
std::string g_program_path;

std::string generate_private_key_pem() {
    std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(EVP_RSA_gen(2048), EVP_PKEY_free);
    if (!key)
        return {};
    std::unique_ptr<BIO, decltype(&BIO_free)> bio(BIO_new(BIO_s_mem()), BIO_free);
    if (!bio)
        return {};
    if (PEM_write_bio_PrivateKey(bio.get(), key.get(), nullptr, nullptr, 0, nullptr, nullptr) != 1)
        return {};
    char* data = nullptr;
    const long size = BIO_get_mem_data(bio.get(), &data);
    if (size <= 0 || data == nullptr)
        return {};
    return std::string(data, static_cast<std::size_t>(size));
}

// path::string() uses the ANSI code page on Windows; the library takes UTF-8.
std::string utf8(const std::filesystem::path& path) {
    const std::u8string text = path.u8string();
    return std::string(text.begin(), text.end());
}

} // namespace

TempTree::TempTree(std::string_view label) {
    static int counter = 0;
    const auto path = std::filesystem::temp_directory_path() /
                      ("karu_" + std::string(label) + "_" + std::to_string(os::pid()) + "_" +
                       std::to_string(++counter));
    std::error_code error;
    std::filesystem::remove_all(path, error);
    std::filesystem::create_directories(path, error);
    root_ = utf8(path);
}

TempTree::~TempTree() {
    std::error_code error;
    std::filesystem::remove_all(os::path_from_utf8(root_), error);
}

std::string TempTree::write(std::string_view relative, std::string_view contents) const {
    const auto full =
        std::filesystem::path(os::path_from_utf8(root_)) / os::path_from_utf8(relative);
    std::error_code error;
    std::filesystem::create_directories(full.parent_path(), error);
    std::ofstream stream(full, std::ios::binary | std::ios::trunc);
    stream.write(contents.data(), static_cast<std::streamsize>(contents.size()));
    stream.close();
    return utf8(full);
}

std::string TempTree::absent(std::string_view relative) const {
    return utf8(std::filesystem::path(os::path_from_utf8(root_)) / os::path_from_utf8(relative));
}

const std::string& test_private_key_pem() {
    static const std::string key = generate_private_key_pem();
    return key;
}

void set_program_path(const char* argv0) {
    std::error_code error;
    const auto absolute = std::filesystem::absolute(os::path_from_utf8(argv0), error);
    g_program_path = error ? std::string(argv0) : absolute.string();
}

std::string credential_process_command(std::string_view mode) {
    return "\"" + g_program_path + "\" --credential-helper=" + std::string(mode);
}

bool run_credential_helper(int argc, char** argv, int& exit_code) {
    constexpr std::string_view flag = "--credential-helper=";
    if (argc < 2)
        return false;
    const std::string_view argument(argv[1]);
    if (!argument.starts_with(flag))
        return false;
    const std::string_view mode = argument.substr(flag.size());

    if (mode == "fail") {
        // Silent: the exit status is the whole signal, and a line on stderr
        // would look like a real failure in a CI log.
        exit_code = 3;
        return true;
    }
    if (mode == "incomplete") {
        std::fputs(R"({"Version":1,"AccessKeyId":"AKIAHELPER"})", stdout);
        exit_code = 0;
        return true;
    }
    if (mode == "bad-expiration") {
        std::fputs(R"({"Version":1,"AccessKeyId":"AKIAHELPER",)"
                   R"("SecretAccessKey":"helper-secret","Expiration":"tomorrow"})",
                   stdout);
        exit_code = 0;
        return true;
    }
    if (mode == "long-term") {
        std::fputs(R"({"Version":1,"AccessKeyId":"AKIAHELPER","SecretAccessKey":"helper-secret"})",
                   stdout);
        exit_code = 0;
        return true;
    }
    if (mode == "no-key") {
        std::fputs(R"({"Version":1,"SecretAccessKey":"helper-secret"})", stdout);
        exit_code = 0;
        return true;
    }
    if (mode == "hang") {
        // Outlives any timeout the suite configures, so the caller exercises
        // the deadline rather than the exit path.
        std::this_thread::sleep_for(std::chrono::seconds(30));
        exit_code = 0;
        return true;
    }
    if (mode == "flood") {
        // More than the 1 MiB credential_process output limit.
        const std::string chunk(64 * 1024, 'x');
        for (int index = 0; index < 32; ++index)
            std::fwrite(chunk.data(), 1, chunk.size(), stdout);
        exit_code = 0;
        return true;
    }
    // "ok" and anything else: a complete, unexpired credential document.
    const std::string body = std::string(R"({"Version":1,"AccessKeyId":"AKIAHELPER",)") +
                             R"("SecretAccessKey":"helper-secret","SessionToken":"helper-token",)" +
                             R"("Expiration":")" + iso8601_in(3600) + R"("})";
    std::fwrite(body.data(), 1, body.size(), stdout);
    exit_code = 0;
    return true;
}

void set_fixture_port(int port) {
    g_fixture_port = port;
}

int fixture_port() {
    return g_fixture_port;
}

std::string fixture_url(std::string_view route) {
    return "http://127.0.0.1:" + std::to_string(g_fixture_port) + std::string(route);
}

std::string fixture_request_body(int line, std::string_view route) {
    auto response = backends::credential_request("GET", fixture_url(route), {}, {}, 5, {});
    if (!response) {
        fail(line, "could not read fixture route " + std::string(route) + ": " +
                       response.error().message);
        return {};
    }
    if (response->status != 200) {
        fail(line, "fixture route " + std::string(route) + " returned HTTP " +
                       std::to_string(response->status));
        return {};
    }
    return response->body;
}

void reset_fixture_requests(int line) {
    static_cast<void>(fixture_request_body(line, "/_reset"));
}

namespace {

// The recorded requests are serialised in arrival order, so one entry runs from
// its own opening brace to the next one.
std::vector<std::string> recorded_requests() {
    const std::string document = fixture_request_body(__LINE__, "/_requests");
    constexpr std::string_view opening = "{\"path\":";
    std::vector<std::size_t> starts;
    for (std::size_t at = document.find(opening); at != std::string::npos;
         at = document.find(opening, at + 1))
        starts.push_back(at);
    std::vector<std::string> entries;
    for (std::size_t index = 0; index < starts.size(); ++index) {
        const std::size_t end = index + 1 < starts.size() ? starts[index + 1] : document.size();
        entries.push_back(document.substr(starts[index], end - starts[index]));
    }
    return entries;
}

} // namespace

std::string last_request(std::string_view route) {
    std::string found;
    for (const std::string& entry : recorded_requests()) {
        const std::string recorded_path = backends::json_string(entry, "path").value_or("");
        if (recorded_path == route)
            found = entry;
    }
    return found;
}

int count_requests(std::string_view route) {
    int count = 0;
    for (const std::string& entry : recorded_requests())
        count += backends::json_string(entry, "path").value_or("") == route ? 1 : 0;
    return count;
}

std::string request_field(std::string_view entry, std::string_view name) {
    if (auto value = backends::json_string(entry, name))
        return std::move(*value);
    const auto headers = backends::json_object(entry, "headers");
    return headers ? backends::json_string(*headers, name).value_or("") : "";
}

ConfigBuilder empty_builder() {
    return ConfigBuilder(false);
}

std::string iso8601_in(std::int64_t seconds_from_now) {
    const std::time_t when = std::time(nullptr) + static_cast<std::time_t>(seconds_from_now);
    std::tm utc{};
#ifdef _WIN32
    gmtime_s(&utc, &when);
#else
    gmtime_r(&when, &utc);
#endif
    char buffer[32] = {};
    std::strftime(buffer, sizeof(buffer), "%Y-%m-%dT%H:%M:%SZ", &utc);
    return buffer;
}

} // namespace karu::test
