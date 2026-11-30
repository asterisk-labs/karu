// End-to-end HTTP checks against tests/http_server.py.

#include "karu/karu.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

int failures = 0;

unsigned char expected_byte(std::size_t offset) {
    return static_cast<unsigned char>((offset * 31 + 7) & 0xff);
}

void check(bool condition, const char* message) {
    if (condition)
        return;
    ++failures;
    std::fprintf(stderr, "FAIL: %s (%s)\n", message, karu_last_error());
}

karu_status fetch(karu_client* client, const std::string& uri, std::uint64_t offset,
                  std::span<unsigned char> destination, const char* if_match = nullptr) {
    karu_locator* locator = nullptr;
    const karu_status resolved = karu_resolve(uri.c_str(), &locator);
    if (resolved != KARU_OK)
        return resolved;
    const karu_req request{locator, offset,  destination.size(), destination.data(),
                           nullptr, if_match};
    const karu_status status = karu_client_fetch(client, &request, 1);
    karu_locator_free(locator);
    return status;
}

struct CountedRead {
    karu_status status = KARU_OK;
    std::string detail;
    karu_batch_stats stats = KARU_BATCH_STATS_INIT;
};

// Read one range through a batch, keeping its counters.
CountedRead fetch_counted(karu_client* client, const std::string& uri, std::uint64_t offset,
                          std::span<unsigned char> destination) {
    CountedRead read;
    karu_locator* locator = nullptr;
    read.status = karu_resolve(uri.c_str(), &locator);
    if (read.status != KARU_OK)
        return read;
    const karu_req request{locator, offset, destination.size(), destination.data(),
                           nullptr, nullptr};
    karu_batch* batch = nullptr;
    read.status = karu_client_submit(client, &request, 1, &batch);
    if (read.status == KARU_OK) {
        karu_done done{};
        read.status = karu_batch_next(batch, &done, -1);
        if (read.status == KARU_OK)
            read.status = done.status;
        read.detail = karu_last_error();
        check(karu_batch_get_stats(batch, &read.stats) == KARU_OK, "read counted batch stats");
        karu_batch_free(batch);
    }
    karu_locator_free(locator);
    return read;
}

void check_bytes(std::span<const unsigned char> bytes, std::size_t offset, const char* message) {
    for (std::size_t index = 0; index < bytes.size(); ++index) {
        if (bytes[index] != expected_byte(offset + index)) {
            check(false, message);
            return;
        }
    }
}

int drain_success(karu_batch* batch, const char* message) {
    int completed = 0;
    for (;;) {
        karu_done done{};
        const karu_status status = karu_batch_next(batch, &done, -1);
        if (status == KARU_END)
            return completed;
        check(status == KARU_OK && done.status == KARU_OK, message);
        ++completed;
    }
}

karu_status read_ends(karu_client* client, const std::string& uri, std::span<unsigned char> head,
                      std::span<unsigned char> tail, karu_object_info& info) {
    karu_locator* locator = nullptr;
    const karu_status resolved = karu_resolve(uri.c_str(), &locator);
    if (resolved != KARU_OK)
        return resolved;
    info = karu_object_info{};
    info.struct_size = sizeof(info);
    const karu_status status = karu_client_read_ends(client, locator, head.data(), head.size(),
                                                     tail.data(), tail.size(), &info);
    karu_locator_free(locator);
    return status;
}

struct RefreshState {
    karu_credentials_kind kind;
    const char* cache_prefix;
    int calls = 0;
};

struct SlowCredentialsState {
    std::atomic<int> active{0};
    std::atomic<bool> release{false};
};

struct DownloadProgress {
    int calls = 0;
    std::uint64_t completed = 0;
    std::uint64_t total = 0;
    bool cancel = false;
};

int download_progress(void* data, std::uint64_t completed, std::uint64_t total) {
    auto& progress = *static_cast<DownloadProgress*>(data);
    ++progress.calls;
    progress.completed = completed;
    progress.total = total;
    return progress.cancel ? 0 : 1;
}

// One directory per run, so concurrent runs and leftover files cannot collide.
class ScratchDirectory {
  public:
    ScratchDirectory() {
        std::random_device random;
        do {
            path_ =
                std::filesystem::temp_directory_path() / ("karu-http-" + std::to_string(random()));
        } while (!std::filesystem::create_directory(path_));
    }
    ~ScratchDirectory() {
        std::error_code error;
        std::filesystem::remove_all(path_, error);
    }
    ScratchDirectory(const ScratchDirectory&) = delete;
    ScratchDirectory& operator=(const ScratchDirectory&) = delete;

    [[nodiscard]] std::filesystem::path operator/(std::string_view name) const {
        return path_ / name;
    }

  private:
    std::filesystem::path path_;
};

bool has_temporary_for(const std::filesystem::path& destination) {
    const std::string prefix = destination.filename().string() + ".karu.part.";
    std::error_code error;
    for (const auto& entry :
         std::filesystem::directory_iterator(destination.parent_path(), error)) {
        if (entry.path().filename().string().starts_with(prefix))
            return true;
    }
    return false;
}

karu_status refresh_credentials(void* data, karu_credentials_kind kind, const char*,
                                karu_credentials* out) {
    auto& state = *static_cast<RefreshState*>(data);
    ++state.calls;
    if (kind != state.kind)
        return KARU_ERR_CREDENTIALS;
    *out = karu_credentials{};
    const char* token = state.calls == 1 ? "stale" : "fresh";
    if (kind == KARU_CREDENTIALS_GCS || kind == KARU_CREDENTIALS_AZURE) {
        out->bearer_token = token;
    } else {
        out->access_key_id = "access";
        out->secret_access_key = "secret";
        out->session_token = token;
    }
    out->cache_prefix = state.cache_prefix;
    out->expires_at = static_cast<std::int64_t>(std::time(nullptr)) + 3600;
    return KARU_OK;
}

karu_status slow_credentials(void* data, karu_credentials_kind kind, const char*,
                             karu_credentials* out) {
    auto& state = *static_cast<SlowCredentialsState*>(data);
    state.active.fetch_add(1, std::memory_order_relaxed);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!state.release.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    state.active.fetch_sub(1, std::memory_order_relaxed);
    if (kind != KARU_CREDENTIALS_GCS)
        return KARU_ERR_CREDENTIALS;
    *out = karu_credentials{};
    out->bearer_token = "token";
    return KARU_OK;
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 2)
        return 2;
    const std::string base = "http://127.0.0.1:" + std::string(argv[1]);
    const ScratchDirectory scratch;

    karu_config* config = nullptr;
    karu_client* client = nullptr;
    check(karu_config_create_empty(&config) == KARU_OK, "create config");
    check(karu_config_set_option(config, "KARU_MAX_ATTEMPTS", "2") == KARU_OK, "set attempts");
    check(karu_config_set_option(config, "KARU_COALESCE_GAP", "1") == KARU_OK, "set coalescing");
    check(karu_client_create(config, &client) == KARU_OK, "create client");
    karu_config_free(config);

    std::array<unsigned char, 333> range{};
    check(fetch(client, base + "/object", 127, range) == KARU_OK, "206 range read");

    // A host name is looked up once and reaches libcurl through CURLOPT_RESOLVE.
    std::array<unsigned char, 333> named{};
    check(fetch(client, "http://localhost:" + std::string(argv[1]) + "/object", 127, named) ==
                  KARU_OK &&
              named == range,
          "range read through a resolved host name");
    check_bytes(range, 127, "206 range contents");

    std::array<unsigned char, 333> chunked{};
    check(fetch(client, base + "/chunked", 127, chunked) == KARU_OK, "chunked 206 range read");
    check_bytes(chunked, 127, "chunked 206 range contents");

    std::array<unsigned char, 1> user_agent_byte{};
    check(fetch(client, base + "/user-agent", 0, user_agent_byte) == KARU_OK,
          "default User-Agent reaches the server");

    karu_locator* object = nullptr;
    check(karu_resolve((base + "/object").c_str(), &object) == KARU_OK, "resolve object");
    std::uint64_t size = 0;
    check(karu_client_size(client, object, &size) == KARU_OK && size == 4096,
          "size from Content-Range");

    karu_locator* reusable_size = nullptr;
    check(karu_resolve((base + "/size-reuse").c_str(), &reusable_size) == KARU_OK,
          "resolve reusable size endpoint");
    for (int attempt = 0; attempt < 10; ++attempt) {
        check(karu_client_size(client, reusable_size, &size) == KARU_OK && size == 4096,
              "successive size calls reuse their connection");
    }
    karu_locator_free(reusable_size);

    karu_locator* concurrent_size = nullptr;
    check(karu_resolve((base + "/concurrent-size").c_str(), &concurrent_size) == KARU_OK,
          "resolve concurrent size endpoint");
    std::atomic<int> size_failures{0};
    std::array<std::thread, 4> size_workers;
    for (std::thread& worker : size_workers) {
        worker = std::thread([&] {
            for (int attempt = 0; attempt < 4; ++attempt) {
                std::uint64_t concurrent_result = 0;
                if (karu_client_size(client, concurrent_size, &concurrent_result) != KARU_OK ||
                    concurrent_result != 4096) {
                    size_failures.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }
    for (std::thread& worker : size_workers)
        worker.join();
    check(size_failures.load(std::memory_order_relaxed) == 0, "concurrent size calls");
    karu_locator_free(concurrent_size);

    karu_locator* unknown_size = nullptr;
    check(karu_resolve((base + "/unknown-size").c_str(), &unknown_size) == KARU_OK,
          "resolve unknown size");
    check(karu_client_size(client, unknown_size, &size) == KARU_ERR_HTTP,
          "unknown Content-Range total rejected");
    karu_locator_free(unknown_size);

    karu_locator* oversized_size_body = nullptr;
    check(karu_resolve((base + "/oversized-size-body").c_str(), &oversized_size_body) == KARU_OK,
          "resolve oversized size body endpoint");
    check(karu_client_size(client, oversized_size_body, &size) == KARU_ERR_HTTP,
          "oversized size response rejected");
    karu_locator_free(oversized_size_body);

    karu_locator* missing_size_body = nullptr;
    check(karu_resolve((base + "/missing-size-body").c_str(), &missing_size_body) == KARU_OK,
          "resolve missing size body endpoint");
    check(karu_client_size(client, missing_size_body, &size) == KARU_ERR_HTTP,
          "missing size response body rejected");
    karu_locator_free(missing_size_body);

    karu_locator* invalid_empty_size = nullptr;
    check(karu_resolve((base + "/invalid-empty-size").c_str(), &invalid_empty_size) == KARU_OK,
          "resolve invalid empty size");
    check(karu_client_size(client, invalid_empty_size, &size) == KARU_ERR_HTTP,
          "malformed 416 Content-Range rejected");
    karu_locator_free(invalid_empty_size);

    karu_locator* empty = nullptr;
    check(karu_resolve((base + "/empty").c_str(), &empty) == KARU_OK, "resolve empty object");
    check(karu_client_size(client, empty, &size) == KARU_OK && size == 0,
          "empty object size from Content-Range");
    const auto empty_download_path = scratch / "karu-http-download-empty.bin";
    std::error_code empty_download_error;
    std::filesystem::remove(empty_download_path, empty_download_error);
    karu_download_result empty_download = KARU_DOWNLOAD_RESULT_INIT;
    check(karu_client_download(client, empty, empty_download_path.string().c_str(), nullptr,
                               &empty_download) == KARU_OK &&
              empty_download.size == 0 && empty_download.downloaded == 0 &&
              std::filesystem::file_size(empty_download_path) == 0,
          "empty object downloads as an empty file");
    std::filesystem::remove(empty_download_path, empty_download_error);
    karu_locator_free(empty);

    karu_locator* no_content = nullptr;
    check(karu_resolve((base + "/no-content").c_str(), &no_content) == KARU_OK,
          "resolve no-content response");
    check(karu_client_size(client, no_content, &size) == KARU_ERR_HTTP,
          "unexpected size response rejected");
    karu_locator_free(no_content);

    std::array<unsigned char, 100> ignored{};
    check(fetch(client, base + "/ignore-range", 100, ignored) == KARU_OK, "server ignoring Range");
    check_bytes(ignored, 100, "ignored Range contents");

    std::array<unsigned char, 16> clipped{};
    const karu_req clipped_request{object, 4090, clipped.size(), clipped.data(), nullptr, nullptr};
    karu_batch* clipped_batch = nullptr;
    check(karu_client_submit(client, &clipped_request, 1, &clipped_batch) == KARU_OK,
          "submit range clipped at object end");
    karu_done clipped_done{};
    check(karu_batch_next(clipped_batch, &clipped_done, -1) == KARU_OK,
          "receive clipped range completion");
    check(clipped_done.status == KARU_ERR_RANGE, "range clipped at object end");
    check(clipped_done.got == 6, "clipped range reports its valid prefix");
    check_bytes(std::span(clipped).first(6), 4090, "clipped range contents");
    karu_batch_free(clipped_batch);

    std::array<unsigned char, 16> small{};
    check(fetch(client, base + "/redirect", 21, small) == KARU_OK, "same-origin redirect");
    check_bytes(small, 21, "redirect contents");
    check(fetch(client, base + "/redirect-cross-origin", 21, small) == KARU_OK,
          "headerless cross-origin redirect");
    check_bytes(small, 21, "headerless cross-origin redirect contents");
    check(fetch(client, base + "/redirect-ftp", 0, small) == KARU_ERR_NETWORK,
          "non-HTTP redirect rejected");
    karu_locator* redirected = nullptr;
    check(karu_resolve((base + "/redirect-ftp").c_str(), &redirected) == KARU_OK,
          "resolve non-HTTP redirect");
    check(karu_client_size(client, redirected, &size) == KARU_ERR_NETWORK,
          "non-HTTP size redirect rejected");
    karu_locator_free(redirected);

    karu_config* custom_header_config = nullptr;
    karu_client* custom_header_client = nullptr;
    check(karu_config_create_empty(&custom_header_config) == KARU_OK,
          "create custom-header config");
    check(karu_config_set_option(custom_header_config, "KARU_HTTP_HEADERS",
                                 "X-Karu-Secret: sentinel") == KARU_OK,
          "set custom redirect header");
    check(karu_client_create(custom_header_config, &custom_header_client) == KARU_OK,
          "create custom-header client");
    karu_config_free(custom_header_config);

    check(fetch(custom_header_client, base + "/redirect-same-origin-header", 21, small) == KARU_OK,
          "custom header retained on same-origin redirect");
    check(fetch(custom_header_client, base + "/redirect-relative-colon", 21, small) == KARU_OK,
          "colon in same-origin relative redirect");
    check_bytes(small, 21, "relative redirect with colon contents");
    check(fetch(custom_header_client, base + "/redirect-cross-origin", 21, small) == KARU_ERR_HTTP,
          "custom header blocks cross-origin redirect");
    check(std::strstr(karu_last_error(), "cross-origin redirect") != nullptr,
          "cross-origin redirect error is precise");

    karu_locator* cross_origin_size = nullptr;
    check(karu_resolve((base + "/redirect-cross-origin").c_str(), &cross_origin_size) == KARU_OK,
          "resolve custom-header size redirect");
    check(karu_client_size(custom_header_client, cross_origin_size, &size) == KARU_ERR_HTTP,
          "custom header blocks cross-origin size redirect");
    karu_locator_free(cross_origin_size);

    karu_locator* relative_colon_size = nullptr;
    check(karu_resolve((base + "/redirect-relative-colon").c_str(), &relative_colon_size) ==
              KARU_OK,
          "resolve relative redirect containing colon");
    check(karu_client_size(custom_header_client, relative_colon_size, &size) == KARU_OK &&
              size == 4096,
          "colon in same-origin relative size redirect");
    karu_locator_free(relative_colon_size);

    check(fetch(custom_header_client, base + "/redirect-no-reason", 21, small) == KARU_ERR_HTTP &&
              std::strstr(karu_last_error(), "cross-origin redirect") != nullptr,
          "custom header blocks a redirect without a reason phrase");
    karu_locator* no_reason_size = nullptr;
    check(karu_resolve((base + "/redirect-no-reason").c_str(), &no_reason_size) == KARU_OK,
          "resolve redirect without a reason phrase");
    check(karu_client_size(custom_header_client, no_reason_size, &size) == KARU_ERR_HTTP &&
              std::strstr(karu_last_error(), "cross-origin redirect") != nullptr,
          "custom header blocks a size redirect without a reason phrase");
    karu_locator_free(no_reason_size);

    std::array<unsigned char, 1> leak_status{};
    check(fetch(custom_header_client, base + "/redirect-leak-status", 0, leak_status) == KARU_OK,
          "read redirect leak status");
    check(leak_status[0] == 0, "custom header never reached redirect target");
    karu_client_free(custom_header_client);
    check(fetch(client, base + "/retry", 31, small) == KARU_OK, "retry after 503");
    check_bytes(small, 31, "retry contents");
    check(fetch(client, base + "/large-error-retry", 31, small) == KARU_OK,
          "large error body keeps the connection reusable");
    check_bytes(small, 31, "large error retry contents");

    karu_locator* large_size = nullptr;
    check(karu_resolve((base + "/large-size-retry").c_str(), &large_size) == KARU_OK,
          "resolve large-error size endpoint");
    check(karu_client_size(client, large_size, &size) == KARU_OK && size == 4096,
          "large size error keeps the connection reusable");
    karu_locator_free(large_size);

    karu_config* timeout_config = nullptr;
    karu_client* timeout_client = nullptr;
    check(karu_config_create_empty(&timeout_config) == KARU_OK, "create timeout config");
    check(karu_config_set_option(timeout_config, "KARU_MAX_ATTEMPTS", "16") == KARU_OK,
          "set timeout attempts");
    check(karu_config_set_option(timeout_config, "KARU_REQUEST_TIMEOUT", "1") == KARU_OK,
          "set request timeout");
    check(karu_client_create(timeout_config, &timeout_client) == KARU_OK, "create timeout client");

    auto started = std::chrono::steady_clock::now();
    check(fetch(timeout_client, base + "/retry-after-deadline", 0, small) == KARU_TIMEOUT,
          "read retry delay respects request timeout");
    auto elapsed = std::chrono::steady_clock::now() - started;
    check(elapsed < std::chrono::seconds(2), "read retry deadline fails promptly");
    check(std::strstr(karu_last_error(), "request timeout") != nullptr,
          "read retry timeout detail");

    karu_locator* retrying_size = nullptr;
    check(karu_resolve((base + "/retry-after-deadline").c_str(), &retrying_size) == KARU_OK,
          "resolve retrying size endpoint");
    started = std::chrono::steady_clock::now();
    check(karu_client_size(timeout_client, retrying_size, &size) == KARU_TIMEOUT,
          "size retry delay respects request timeout");
    elapsed = std::chrono::steady_clock::now() - started;
    check(elapsed < std::chrono::seconds(2), "size retry deadline fails promptly");
    karu_locator_free(retrying_size);

    karu_locator* dated_retry = nullptr;
    check(karu_resolve((base + "/retry-date-deadline").c_str(), &dated_retry) == KARU_OK,
          "resolve dated retry endpoint");
    check(karu_client_size(timeout_client, dated_retry, &size) == KARU_TIMEOUT,
          "size honors an HTTP-date Retry-After");
    karu_locator_free(dated_retry);

    started = std::chrono::steady_clock::now();
    check(fetch(timeout_client, base + "/slow", 0, small) == KARU_TIMEOUT,
          "active read respects request timeout");
    elapsed = std::chrono::steady_clock::now() - started;
    check(elapsed < std::chrono::seconds(3), "active read timeout is bounded");

    karu_locator* slow_size = nullptr;
    check(karu_resolve((base + "/slow").c_str(), &slow_size) == KARU_OK,
          "resolve slow size endpoint");
    started = std::chrono::steady_clock::now();
    check(karu_client_size(timeout_client, slow_size, &size) == KARU_TIMEOUT,
          "active size probe respects request timeout");
    elapsed = std::chrono::steady_clock::now() - started;
    check(elapsed < std::chrono::seconds(3), "active size timeout is bounded");
    karu_locator_free(slow_size);
    karu_client_free(timeout_client);
    karu_config_free(timeout_config);

    const CountedRead missing = fetch_counted(client, base + "/missing", 0, small);
    check(missing.status == KARU_ERR_NOT_FOUND && missing.stats.retries == 0, "404 mapping");
    const CountedRead unauthorized = fetch_counted(client, base + "/unauthorized", 0, small);
    check(unauthorized.status == KARU_ERR_AUTH && unauthorized.stats.retries == 0, "401 mapping");
    const CountedRead not_implemented = fetch_counted(client, base + "/not-implemented", 0, small);
    check(not_implemented.status == KARU_ERR_HTTP && not_implemented.stats.retries == 0,
          "501 is not retried");
    check(fetch(client, base + "/utf8-error", 0, small) == KARU_ERR_NOT_FOUND &&
              std::string_view(karu_last_error()).ends_with("\xc3\xa9"),
          "error summary is cut between UTF-8 sequences");
    check(fetch(client, base + "/precondition", 0, small, "\"wrong\"") == KARU_ERR_PRECONDITION,
          "412 mapping");
    check(fetch(client, base + "/precondition", 0, small, "\"v1\"") == KARU_OK, "matching ETag");

    karu_locator* truncated = nullptr;
    check(karu_resolve((base + "/truncated").c_str(), &truncated) == KARU_OK,
          "resolve truncated response");
    std::array<unsigned char, 32> truncated_bytes{};
    const karu_req truncated_request{
        truncated, 0, truncated_bytes.size(), truncated_bytes.data(), nullptr, nullptr};
    karu_batch* truncated_batch = nullptr;
    check(karu_client_submit(client, &truncated_request, 1, &truncated_batch) == KARU_OK,
          "submit truncated response");
    karu_done truncated_done{};
    check(karu_batch_next(truncated_batch, &truncated_done, -1) == KARU_OK,
          "receive truncated completion");
    check(truncated_done.status == KARU_ERR_NETWORK, "truncated response status");
    check(truncated_done.got == 0, "failed transfer exposes no readable prefix");
    karu_batch_free(truncated_batch);
    karu_locator_free(truncated);

    // Resume only with a strong ETag; otherwise reread the full range.
    const auto resume_verdict = [&](const char* scenario) {
        std::array<unsigned char, 1> verdict{};
        return fetch(client, base + "/resume-verdict/" + scenario, 0, verdict) == KARU_OK &&
               verdict[0] == 1;
    };
    std::array<unsigned char, 300> resumed{};
    check(fetch(client, base + "/resume/strong", 100, resumed) == KARU_OK,
          "interrupted body resumes");
    check_bytes(resumed, 100, "resumed contents");
    check(resume_verdict("strong"), "resume asks for the missing bytes with If-Match");

    resumed.fill(0);
    check(fetch(client, base + "/resume/caller", 100, resumed, "\"v1\"") == KARU_OK,
          "interrupted body resumes under the caller's if_match");
    check_bytes(resumed, 100, "caller-pinned resumed contents");
    check(resume_verdict("caller"), "resume keeps the caller's If-Match");

    resumed.fill(0);
    check(fetch(client, base + "/resume/weak", 100, resumed) == KARU_OK,
          "interrupted body with a weak ETag restarts");
    check_bytes(resumed, 100, "restarted contents");
    check(resume_verdict("weak"), "a weak ETag restarts the whole range unpinned");

    resumed.fill(0);
    check(fetch(client, base + "/resume/invalid", 100, resumed) == KARU_OK,
          "an unquoted ETag cannot pin a resumed read");
    check_bytes(resumed, 100, "restarted contents after an invalid ETag");
    check(resume_verdict("invalid"), "invalid ETag restarts the whole range unpinned");

    // Both versions satisfy these conditions, but their bytes must not be mixed.
    for (const auto& [scenario, pin] :
         std::array{std::pair{"wildcard", "*"}, std::pair{"list", "\"v1\", \"v2\""}}) {
        resumed.fill(0);
        check(fetch(client, base + "/resume/" + scenario, 100, resumed, pin) == KARU_OK,
              "a condition allowing multiple versions restarts the read");
        check_bytes(resumed, 100, "all bytes come from the replacement version");
        check(resume_verdict(scenario),
              "retry preserves the condition and requests the full range");
    }

    karu_locator* resume_object = nullptr;
    check(karu_resolve((base + "/resume/scatter").c_str(), &resume_object) == KARU_OK,
          "resolve coalesced resume object");
    std::array<unsigned char, 50> resume_first{};
    std::array<unsigned char, 100> resume_second{};
    const std::array<karu_req, 2> resume_reads{{
        {resume_object, 100, resume_first.size(), resume_first.data(), nullptr, nullptr},
        {resume_object, 150, resume_second.size(), resume_second.data(), nullptr, nullptr},
    }};
    check(karu_client_fetch(client, resume_reads.data(), resume_reads.size()) == KARU_OK,
          "coalesced transfer resumes");
    check_bytes(resume_first, 100, "first part before the cut");
    check_bytes(resume_second, 150, "second part across the cut");
    check(resume_verdict("scatter"), "coalesced transfer resumes from the cut");
    karu_locator_free(resume_object);

    karu_config* changed_config = nullptr;
    karu_client* changed_client = nullptr;
    check(karu_config_create_empty(&changed_config) == KARU_OK, "create replaced-object config");
    check(karu_config_set_option(changed_config, "KARU_MAX_ATTEMPTS", "3") == KARU_OK,
          "set replaced-object attempts");
    check(karu_client_create(changed_config, &changed_client) == KARU_OK,
          "create replaced-object client");
    karu_config_free(changed_config);
    resumed.fill(0);
    check(fetch(changed_client, base + "/resume/changed", 100, resumed) == KARU_OK,
          "object replaced during a resumed read");
    // The replacement must overwrite the old prefix too.
    check_bytes(resumed, 100, "replaced object read whole from the new version");
    karu_client_free(changed_client);
    {
        std::array<unsigned char, 1> verdict{};
        check(fetch(client, base + "/resume-verdict/changed", 0, verdict) == KARU_OK &&
                  verdict[0] == 1,
              "a replaced object is read again from the start");
    }

    // On a full-body retry, only the original offset counts toward the
    // fallback limit. Adding the retained prefix would reject this read.
    karu_config* ignored_config = nullptr;
    karu_client* ignored_client = nullptr;
    check(karu_config_create_empty(&ignored_config) == KARU_OK, "create ignored-range config");
    check(karu_config_set_option(ignored_config, "KARU_RANGE_FALLBACK_LIMIT", "200") == KARU_OK,
          "set ignored-range fallback limit");
    check(karu_client_create(ignored_config, &ignored_client) == KARU_OK,
          "create ignored-range client");
    karu_config_free(ignored_config);
    resumed.fill(0);
    check(fetch(ignored_client, base + "/resume/ignored", 100, resumed) == KARU_OK,
          "resumed attempt answered with the whole object");
    check_bytes(resumed, 100, "range taken again from the whole object");
    karu_client_free(ignored_client);
    check(resume_verdict("ignored"), "the retry still asks for the rest with If-Match");

    struct BackendCase {
        const char* root;
        const char* endpoint;
        const char* no_sign;
    };
    const std::array backend_cases{
        BackendCase{"s3://bucket", "AWS_S3_ENDPOINT", "AWS_NO_SIGN_REQUEST"},
        BackendCase{"gs://bucket", "GCS_ENDPOINT", "GCS_NO_SIGN_REQUEST"},
        BackendCase{"az://container", "AZURE_STORAGE_ENDPOINT", "AZURE_NO_SIGN_REQUEST"},
        BackendCase{"hf://datasets/org/repo", "HF_ENDPOINT", nullptr},
        BackendCase{"source://account/product", "SOURCE_ENDPOINT", nullptr},
    };
    for (const BackendCase& backend : backend_cases) {
        karu_config* backend_config = nullptr;
        karu_client* backend_client = nullptr;
        check(karu_config_create_empty(&backend_config) == KARU_OK, "create backend config");
        check(karu_config_set_option(backend_config, backend.endpoint, base.c_str()) == KARU_OK,
              "set backend endpoint");
        if (backend.no_sign != nullptr) {
            check(karu_config_set_option(backend_config, backend.no_sign, "YES") == KARU_OK,
                  "set anonymous backend");
        }
        check(karu_client_create(backend_config, &backend_client) == KARU_OK,
              "create backend client");
        karu_config_free(backend_config);

        const std::string root = backend.root;
        std::array<unsigned char, 37> backend_bytes{};
        check(fetch(backend_client, root + "/object", 111, backend_bytes) == KARU_OK,
              "backend range read");
        check_bytes(backend_bytes, 111, "backend range contents");

        karu_locator* backend_object = nullptr;
        check(karu_resolve((root + "/object").c_str(), &backend_object) == KARU_OK,
              "resolve backend object");
        std::uint64_t backend_size = 0;
        check(karu_client_size(backend_client, backend_object, &backend_size) == KARU_OK &&
                  backend_size == 4096,
              "backend size probe");
        karu_locator_free(backend_object);

        std::array<unsigned char, 100> backend_head{};
        std::array<unsigned char, 100> backend_tail{};
        karu_object_info backend_info{};
        check(read_ends(backend_client, root + "/ends/azure", backend_head, backend_tail,
                        backend_info) == KARU_OK &&
                  backend_info.size == 4096 && std::string(backend_info.etag) == "\"e1\"",
              "backend reads both ends");
        check_bytes(backend_head, 0, "backend head contents");
        check_bytes(backend_tail, 3996, "backend tail contents");

        check(fetch(backend_client, root + "/missing", 0, backend_bytes) == KARU_ERR_NOT_FOUND,
              "backend 404 mapping");
        check(fetch(backend_client, root + "/precondition", 0, backend_bytes, "\"wrong\"") ==
                  KARU_ERR_PRECONDITION,
              "backend precondition failure");
        check(fetch(backend_client, root + "/precondition", 0, backend_bytes, "\"v1\"") == KARU_OK,
              "backend matching precondition");
        karu_client_free(backend_client);
    }

    // A batch read resolves the Hugging Face token file on a credential worker
    // and still sends it.
    const auto hf_token_path = scratch / "karu-http-hf-token";
    {
        std::ofstream token_file(hf_token_path, std::ios::binary | std::ios::trunc);
        token_file << "file-token\n";
        check(token_file.good(), "write Hugging Face token file");
    }
    karu_config* hf_config = nullptr;
    karu_client* hf_client = nullptr;
    check(karu_config_create_empty(&hf_config) == KARU_OK, "create Hugging Face config");
    check(karu_config_set_option(hf_config, "HF_ENDPOINT", base.c_str()) == KARU_OK &&
              karu_config_set_option(hf_config, "HF_TOKEN_PATH", hf_token_path.string().c_str()) ==
                  KARU_OK,
          "set Hugging Face endpoint and token file");
    check(karu_client_create(hf_config, &hf_client) == KARU_OK, "create Hugging Face client");
    karu_config_free(hf_config);
    std::array<unsigned char, 37> hf_bytes{};
    check(fetch(hf_client, "hf://datasets/org/repo/require-bearer", 111, hf_bytes) == KARU_OK,
          "batch read sends the token from the token file");
    check_bytes(hf_bytes, 111, "Hugging Face range contents");
    karu_client_free(hf_client);

    const auto ends_verdict = [&](const std::string& path) {
        std::array<unsigned char, 1> verdict{};
        return fetch(client, base + "/ends-verdict" + path, 0, verdict) == KARU_OK &&
               verdict[0] == 1;
    };
    check(ends_verdict("/container/ends/azure"), "Azure reads the tail by offset after the head");

    karu_object_info ends{};
    std::array<unsigned char, 100> head{};
    std::array<unsigned char, 100> tail{};
    check(read_ends(client, base + "/ends/object", head, tail, ends) == KARU_OK &&
              ends.size == 4096 && std::string(ends.etag) == "\"e1\"",
          "read ends reports the size and ETag");
    check_bytes(head, 0, "head contents");
    check_bytes(tail, 3996, "tail contents");
    check(ends_verdict("/ends/object"), "head and suffix go out together");
    for (const char* ignored_suffix : {"/ends/no-suffix", "/ends/whole"}) {
        head.fill(0);
        tail.fill(0);
        check(read_ends(client, base + ignored_suffix, head, tail, ends) == KARU_OK &&
                  ends.size == 4096,
              "read ends when the suffix is ignored");
        check_bytes(head, 0, "head contents when the suffix is ignored");
        check_bytes(tail, 3996, "tail contents when the suffix is ignored");
        check(ends_verdict(ignored_suffix), "the tail by offset carries the head's ETag");
    }
    check(read_ends(client, base + "/ends/changed", head, tail, ends) == KARU_ERR_PRECONDITION,
          "ends from two versions fail");

    tail.fill(0);
    check(read_ends(client, base + "/ends/tail-only", {}, tail, ends) == KARU_OK &&
              ends.size == 4096,
          "read only the tail");
    check_bytes(tail, 3996, "tail-only contents");
    head.fill(0);
    check(read_ends(client, base + "/ends/head-only", head, {}, ends) == KARU_OK &&
              ends.size == 4096,
          "read only the head");
    check_bytes(head, 0, "head-only contents");

    check(read_ends(client, base + "/ends/short", head, tail, ends) == KARU_OK && ends.size == 50,
          "read ends of a short object");
    check_bytes(std::span(head).first(50), 0, "short object head");
    check_bytes(std::span(tail).first(50), 0, "short object tail");
    check(read_ends(client, base + "/ends/empty", head, tail, ends) == KARU_OK && ends.size == 0,
          "read ends of an empty object");

    std::array<unsigned char, 20> window_head{};
    std::array<unsigned char, 20> window_tail{};
    check(read_ends(client, "/vsisubfile/100_50," + base + "/ends/window", window_head, window_tail,
                    ends) == KARU_OK &&
              ends.size == 50 && std::string(ends.etag) == "\"e1\"",
          "read ends of a window");
    check_bytes(window_head, 100, "window head");
    check_bytes(window_tail, 130, "window tail");
    check(ends_verdict("/ends/window"), "a window asks for both ends by offset");
    std::array<unsigned char, 64> covering_head{};
    window_tail.fill(0);
    check(read_ends(client, "/vsisubfile/100_50," + base + "/ends/inside", covering_head,
                    window_tail, ends) == KARU_OK &&
              ends.size == 50,
          "read ends of a window shorter than the head");
    check_bytes(std::span(covering_head).first(50), 100, "window inside the head");
    check_bytes(window_tail, 130, "tail taken from the head");
    check(ends_verdict("/ends/inside"), "a tail inside the head needs no request");
    check(read_ends(client, "/vsisubfile/4000_200," + base + "/ends/past", head, tail, ends) ==
              KARU_ERR_RANGE,
          "a window past the object");

    std::array<unsigned char, 50> open_head{};
    std::array<unsigned char, 200> open_tail{};
    check(read_ends(client, "/vsisubfile/4000," + base + "/ends/open", open_head, open_tail,
                    ends) == KARU_OK &&
              ends.size == 96,
          "read ends of a window open to the end");
    check_bytes(open_head, 4000, "open window head");
    check_bytes(std::span(open_tail).first(96), 4000, "suffix trimmed to the window");

    const karu_status bad_start = fetch(client, base + "/bad-range", 10, small);
    const std::string bad_start_detail = karu_last_error();
    check(bad_start == KARU_ERR_HTTP, "invalid Content-Range");
    check(bad_start_detail.find("Content-Range [0, 15] does not satisfy requested [10, 25]") !=
              std::string::npos,
          "Content-Range start mismatch is precise");
    const karu_status bad_end = fetch(client, base + "/bad-range-end", 10, small);
    const std::string bad_end_detail = karu_last_error();
    check(bad_end == KARU_ERR_HTTP, "oversized Content-Range rejected");
    check(bad_end_detail.find("Content-Range [10, 26] does not satisfy requested [10, 25]") !=
              std::string::npos,
          "Content-Range end mismatch is precise");

    for (const char* path : {"/non-authoritative", "/no-content"}) {
        check(fetch(client, base + path, 100, small) == KARU_ERR_HTTP &&
                  std::strstr(karu_last_error(), "response to a range request") != nullptr,
              "only 200 and 206 answer a range read");
    }
    const CountedRead short_body = fetch_counted(client, base + "/short-chunked", 127, range);
    check(short_body.status == KARU_ERR_NETWORK && short_body.stats.retries == 1 &&
              short_body.detail.find("body has 166 bytes, Content-Range announced 333") !=
                  std::string::npos,
          "a 206 body shorter than its Content-Range is retried");
    const CountedRead long_body = fetch_counted(client, base + "/long-chunked", 4090, clipped);
    check(long_body.status == KARU_ERR_HTTP && long_body.stats.retries == 0 &&
              long_body.detail.find("body exceeds the 6 bytes announced by Content-Range") !=
                  std::string::npos,
          "a 206 body longer than its Content-Range");

    check(fetch(client, base + "/missing?token=do-not-log", 0, small) == KARU_ERR_NOT_FOUND,
          "query-bearing 404 mapping");
    check(std::strstr(karu_last_error(), "do-not-log") == nullptr, "secret query redacted");
    check(std::strstr(karu_last_error(), "<redacted>") != nullptr, "redaction marker present");

    karu_config* strict_config = nullptr;
    karu_client* strict_client = nullptr;
    check(karu_config_create_empty(&strict_config) == KARU_OK, "create strict config");
    check(karu_config_set_option(strict_config, "KARU_RANGE_FALLBACK_LIMIT", "32") == KARU_OK,
          "set fallback limit");
    check(karu_client_create(strict_config, &strict_client) == KARU_OK, "create strict client");
    check(fetch(strict_client, base + "/ignore-range", 100, small) == KARU_ERR_HTTP,
          "large ignored Range rejected");
    karu_client_free(strict_client);
    karu_config_free(strict_config);

    // Cover one loop, several loops, and a loop count capped by concurrency.
    for (const auto& [loops, concurrency] :
         {std::pair{"1", "8"}, std::pair{"16", "3"}, std::pair{"4", "64"}}) {
        karu_config* loop_config = nullptr;
        karu_client* loop_client = nullptr;
        check(karu_config_create_empty(&loop_config) == KARU_OK, "create loop config");
        check(karu_config_set_option(loop_config, "KARU_IO_THREADS", loops) == KARU_OK,
              "set event loops");
        check(karu_config_set_option(loop_config, "KARU_CONCURRENCY", concurrency) == KARU_OK,
              "set loop concurrency");
        check(karu_config_set_option(loop_config, "KARU_COALESCE_GAP", "0") == KARU_OK,
              "keep loop reads separate");
        check(karu_client_create(loop_config, &loop_client) == KARU_OK, "create loop client");
        karu_config_free(loop_config);
        karu_locator* loop_object = nullptr;
        check(karu_resolve((base + "/object").c_str(), &loop_object) == KARU_OK,
              "resolve loop object");
        constexpr std::size_t loop_reads = 48;
        std::array<std::array<unsigned char, 17>, loop_reads> loop_buffers{};
        std::array<karu_req, loop_reads> loop_requests{};
        for (std::size_t index = 0; index < loop_reads; ++index) {
            loop_requests[index] = karu_req{loop_object,
                                            index * 80,
                                            loop_buffers[index].size(),
                                            loop_buffers[index].data(),
                                            reinterpret_cast<void*>(index + 1),
                                            nullptr};
        }
        karu_batch* loop_batch = nullptr;
        check(karu_client_submit(loop_client, loop_requests.data(), loop_requests.size(),
                                 &loop_batch) == KARU_OK,
              "submit across event loops");
        check(drain_success(loop_batch, "event loop completion") == static_cast<int>(loop_reads),
              "every event loop read completes");
        karu_batch_free(loop_batch);
        for (std::size_t index = 0; index < loop_reads; ++index)
            check_bytes(loop_buffers[index], index * 80, "event loop contents");
        karu_locator_free(loop_object);
        karu_client_free(loop_client);
    }

    // Batch counters: a throttled attempt, a resumed body and fresh connections.
    {
        karu_config* stats_config = nullptr;
        karu_client* stats_client = nullptr;
        check(karu_config_create_empty(&stats_config) == KARU_OK, "create stats config");
        check(karu_config_set_option(stats_config, "KARU_COALESCE_GAP", "0") == KARU_OK,
              "keep stats reads separate");
        check(karu_client_create(stats_config, &stats_client) == KARU_OK, "create stats client");
        karu_config_free(stats_config);
        karu_locator* throttled = nullptr;
        karu_locator* cut = nullptr;
        check(karu_resolve((base + "/scatter-retry").c_str(), &throttled) == KARU_OK &&
                  karu_resolve((base + "/resume/stats").c_str(), &cut) == KARU_OK,
              "resolve stats objects");
        std::array<unsigned char, 40> first_stats{};
        std::array<unsigned char, 300> second_stats{};
        const std::array<karu_req, 2> stats_reads{{
            {throttled, 300, first_stats.size(), first_stats.data(), nullptr, nullptr},
            {cut, 100, second_stats.size(), second_stats.data(), nullptr, nullptr},
        }};
        karu_batch* stats_batch = nullptr;
        check(karu_client_submit(stats_client, stats_reads.data(), stats_reads.size(),
                                 &stats_batch) == KARU_OK,
              "submit stats batch");
        check(drain_success(stats_batch, "stats batch completion") == 2, "stats batch completes");
        karu_batch_stats stats = KARU_BATCH_STATS_INIT;
        check(karu_batch_get_stats(stats_batch, &stats) == KARU_OK, "read batch stats");
        check(stats.transfers == 2 && stats.transfers_finished == 2, "stats count transfers");
        check(stats.requested_bytes == 340, "stats count requested bytes");
        // Each attempt delivered 150 bytes; the retry did not repeat the prefix.
        check(stats.received_bytes == 340, "stats count every received body byte");
        check(stats.retries == 2 && stats.throttled == 1 && stats.resumed == 1,
              "stats count retries, throttling and resumes");
        check(stats.new_connections >= 2, "stats count opened connections");
        check(stats.credential_refreshes == 0, "stats count credential refreshes");
        karu_batch_free(stats_batch);
        karu_locator_free(throttled);
        karu_locator_free(cut);
        karu_client_free(stats_client);
        check_bytes(first_stats, 300, "throttled stats contents");
        check_bytes(second_stats, 100, "resumed stats contents");
    }

    // Serial batches smaller than one I/O loop return to the loop that holds
    // their connections, so only the first batch opens any.
    {
        karu_config* serial_config = nullptr;
        karu_client* serial_client = nullptr;
        check(karu_config_create_empty(&serial_config) == KARU_OK, "create serial config");
        check(karu_config_set_option(serial_config, "KARU_COALESCE_GAP", "0") == KARU_OK,
              "keep serial reads separate");
        check(karu_client_create(serial_config, &serial_client) == KARU_OK, "create serial client");
        karu_config_free(serial_config);
        karu_locator* serial_object = nullptr;
        check(karu_resolve((base + "/object").c_str(), &serial_object) == KARU_OK,
              "resolve serial object");
        std::array<std::array<unsigned char, 64>, 4> serial_data{};
        std::array<karu_req, 4> serial_reads{};
        for (std::size_t index = 0; index < serial_reads.size(); ++index) {
            karu_req& read = serial_reads[index];
            read.locator = serial_object;
            read.offset = index * 1000;
            read.length = serial_data[index].size();
            read.buffer = serial_data[index].data();
        }
        std::uint64_t opened = 0;
        for (int round = 0; round < 40; ++round) {
            karu_batch* serial_batch = nullptr;
            check(karu_client_submit(serial_client, serial_reads.data(), serial_reads.size(),
                                     &serial_batch) == KARU_OK,
                  "submit serial batch");
            check(drain_success(serial_batch, "serial batch completion") == 4,
                  "serial batch completes");
            karu_batch_stats stats = KARU_BATCH_STATS_INIT;
            check(karu_batch_get_stats(serial_batch, &stats) == KARU_OK, "read serial stats");
            opened += stats.new_connections;
            karu_batch_free(serial_batch);
        }
        check(opened <= serial_reads.size(),
              "serial batches reuse the connections of the first one");
        karu_locator_free(serial_object);
        karu_client_free(serial_client);
    }

    // A refused connection stops after three attempts even when the client
    // allows eight attempts for other transient failures.
    {
        karu_config* refused_config = nullptr;
        karu_client* refused_client = nullptr;
        check(karu_config_create_empty(&refused_config) == KARU_OK, "create refused config");
        check(karu_client_create(refused_config, &refused_client) == KARU_OK,
              "create refused client");
        karu_config_free(refused_config);
        karu_locator* refused = nullptr;
        check(karu_resolve("http://127.0.0.1:1/object", &refused) == KARU_OK,
              "resolve refused object");
        std::array<unsigned char, 16> refused_buffer{};
        const karu_req refused_read{refused, 0,      refused_buffer.size(), refused_buffer.data(),
                                    nullptr, nullptr};
        karu_batch* refused_batch = nullptr;
        check(karu_client_submit(refused_client, &refused_read, 1, &refused_batch) == KARU_OK,
              "submit refused read");
        karu_done refused_done{};
        check(karu_batch_next(refused_batch, &refused_done, -1) == KARU_OK &&
                  refused_done.status == KARU_ERR_NETWORK,
              "a refused connection fails the read");
        karu_batch_stats refused_stats = KARU_BATCH_STATS_INIT;
        check(karu_batch_get_stats(refused_batch, &refused_stats) == KARU_OK &&
                  refused_stats.retries == 2,
              "a refused connection gets three attempts");
        karu_batch_free(refused_batch);
        karu_locator_free(refused);
        karu_client_free(refused_client);
    }

    // Use stat's ETag to pin the next read.
    const auto stat = [&](const std::string& uri, karu_object_info& info) {
        karu_locator* locator = nullptr;
        if (karu_resolve(uri.c_str(), &locator) != KARU_OK)
            return KARU_ERR_URI;
        info = karu_object_info{};
        info.struct_size = sizeof(info);
        const karu_status status = karu_client_stat(client, locator, &info);
        karu_locator_free(locator);
        return status;
    };
    karu_object_info info{};
    check(stat(base + "/etag", info) == KARU_OK && info.size == 4096 &&
              std::string(info.etag) == "\"e1\"",
          "stat reports size and strong ETag");
    check(fetch(client, base + "/etag", 10, small, info.etag) == KARU_OK, "stat ETag pins a read");
    check(fetch(client, base + "/etag", 10, small, "\"e0\"") == KARU_ERR_PRECONDITION,
          "a stale ETag fails the read");

    const auto download_path = scratch / "karu-http-download.bin";
    const auto cancelled_path = scratch / "karu-http-download-cancelled.bin";
    const auto changed_path = scratch / "karu-http-download-changed.bin";
    const auto probe_path = scratch / "karu-http-download-probe.bin";
    std::error_code download_error;
    std::filesystem::remove(download_path, download_error);
    std::filesystem::remove(cancelled_path, download_error);
    std::filesystem::remove(changed_path, download_error);
    std::filesystem::remove(probe_path, download_error);
    karu_locator* download_object = nullptr;
    check(karu_resolve((base + "/download-retry").c_str(), &download_object) == KARU_OK,
          "resolve download object");
    DownloadProgress progress;
    karu_download_options download_options = KARU_DOWNLOAD_OPTIONS_INIT;
    download_options.chunk_size = 512;
    download_options.parallelism = 3;
    download_options.progress = download_progress;
    download_options.progress_user_data = &progress;
    karu_download_result download_result = KARU_DOWNLOAD_RESULT_INIT;
    check(karu_client_download(client, download_object, download_path.string().c_str(),
                               &download_options, &download_result) == KARU_OK,
          "parallel HTTP download");
    constexpr std::uint64_t download_size = 4096;
    check(download_result.size == download_size && download_result.downloaded == download_size &&
              download_result.received_bytes >= download_size && download_result.retries == 1 &&
              download_result.throttled == 1 &&
              std::string(download_result.etag) == "\"download-v1\"",
          "download result and retry counters");
    check(progress.calls == 8 && progress.completed == download_size &&
              progress.total == download_size,
          "download progress runs for every completed chunk");
    std::array<unsigned char, 1> download_verdict{};
    check(fetch(client, base + "/download-verdict", 0, download_verdict) == KARU_OK &&
              download_verdict[0] == 1,
          "download uses bounded parallel ranges with one ETag");
    {
        std::ifstream input(download_path, std::ios::binary);
        const std::vector<unsigned char> downloaded((std::istreambuf_iterator<char>(input)),
                                                    std::istreambuf_iterator<char>());
        check(downloaded.size() == download_size, "downloaded file has the object size");
        check_bytes(downloaded, 0, "downloaded bytes are in object order");
    }
    check(karu_client_download(client, download_object, download_path.string().c_str(),
                               &download_options, nullptr) == KARU_ERR_IO,
          "download refuses to replace by default");
    download_options.overwrite = 1;
    check(karu_client_download(client, download_object, download_path.string().c_str(),
                               &download_options, nullptr) == KARU_OK,
          "download atomically replaces when requested");
    karu_locator_free(download_object);

    check(karu_resolve((base + "/download-probe").c_str(), &download_object) == KARU_OK,
          "resolve short-probe download object");
    karu_download_options probe_options = KARU_DOWNLOAD_OPTIONS_INIT;
    probe_options.chunk_size = UINT64_C(2) << 20;
    probe_options.parallelism = 3;
    DownloadProgress probe_progress;
    probe_options.progress = download_progress;
    probe_options.progress_user_data = &probe_progress;
    karu_download_result probe_result = KARU_DOWNLOAD_RESULT_INIT;
    constexpr std::uint64_t probe_download_size = UINT64_C(3) * 1024 * 1024 + 123;
    check(karu_client_download(client, download_object, probe_path.string().c_str(), &probe_options,
                               &probe_result) == KARU_OK &&
              probe_result.size == probe_download_size &&
              probe_result.downloaded == probe_download_size && probe_progress.calls == 3 &&
              probe_progress.completed == probe_download_size &&
              std::string(probe_result.etag) == "\"probe-v1\"",
          "large chunks use a short probe before the parallel window");
    std::array<unsigned char, 1> probe_verdict{};
    check(fetch(client, base + "/download-probe-verdict", 0, probe_verdict) == KARU_OK &&
              probe_verdict[0] == 1,
          "short probe and following chunks exactly cover the object");
    {
        std::ifstream input(probe_path, std::ios::binary);
        const std::vector<unsigned char> downloaded((std::istreambuf_iterator<char>(input)),
                                                    std::istreambuf_iterator<char>());
        check(downloaded.size() == probe_download_size, "short-probe download has the object size");
        check_bytes(downloaded, 0, "short-probe download contents");
    }
    karu_locator_free(download_object);
    std::filesystem::remove(probe_path, download_error);

    check(karu_resolve((base + "/download").c_str(), &download_object) == KARU_OK,
          "resolve cancellable download object");
    DownloadProgress cancellation{.cancel = true};
    download_options.overwrite = 0;
    download_options.progress_user_data = &cancellation;
    check(karu_client_download(client, download_object, cancelled_path.string().c_str(),
                               &download_options, nullptr) == KARU_ERR_CANCELLED &&
              !std::filesystem::exists(cancelled_path) && !has_temporary_for(cancelled_path),
          "cancelled download removes its temporary file");
    karu_locator_free(download_object);

    check(karu_resolve((base + "/download-changed").c_str(), &download_object) == KARU_OK,
          "resolve changing download object");
    download_options.progress = nullptr;
    download_options.progress_user_data = nullptr;
    check(karu_client_download(client, download_object, changed_path.string().c_str(),
                               &download_options, nullptr) == KARU_ERR_PRECONDITION &&
              !std::filesystem::exists(changed_path) && !has_temporary_for(changed_path),
          "changed object fails without publishing partial bytes");
    karu_locator_free(download_object);
    std::filesystem::remove(download_path, download_error);
    // Check the response ETag even when the server ignores If-Match.
    check(fetch(client, base + "/ignores-if-match", 10, small, "\"e2\"") == KARU_OK,
          "a pin that matches the response ETag");
    check(fetch(client, base + "/ignores-if-match", 10, small, "\"e1\"") == KARU_ERR_PRECONDITION &&
              std::string_view(karu_last_error()).find("ignored If-Match") !=
                  std::string_view::npos,
          "a server that ignores If-Match cannot hide a changed object");
    check(fetch(client, base + "/ignores-if-match", 10, small, "*") == KARU_OK,
          "a wildcard pin is left to the server");
    check(stat(base + "/weak-etag", info) == KARU_OK && info.size == 4096 && info.etag[0] == '\0',
          "a weak ETag is not reported");
    check(stat(base + "/invalid-etag", info) == KARU_OK && info.size == 4096 &&
              info.etag[0] == '\0',
          "an unquoted ETag is not reported");
    check(stat(base + "/object", info) == KARU_OK && info.size == 4096 && info.etag[0] == '\0',
          "a missing ETag is empty");
    check(stat("/vsisubfile/100_50," + base + "/etag", info) == KARU_OK && info.size == 50 &&
              std::string(info.etag) == "\"e1\"",
          "a bounded window still asks the server for the ETag");
    {
        // Simulate an older caller with a shorter output struct.
        struct {
            std::size_t struct_size;
            std::uint64_t size;
        } older{sizeof(older), 0};
        karu_locator* locator = nullptr;
        check(karu_resolve((base + "/etag").c_str(), &locator) == KARU_OK, "resolve stat object");
        check(karu_client_stat(client, locator, reinterpret_cast<karu_object_info*>(&older)) ==
                      KARU_OK &&
                  older.size == 4096,
              "stat honours a shorter struct_size");
        karu_locator_free(locator);
    }

    // GCS transcoding changes byte offsets. Verify reads and size use the stored bytes.
    karu_config* stored_config = nullptr;
    karu_client* stored_client = nullptr;
    check(karu_config_create_empty(&stored_config) == KARU_OK, "create stored-bytes config");
    check(karu_config_set_option(stored_config, "GCS_ENDPOINT", base.c_str()) == KARU_OK,
          "set stored-bytes endpoint");
    check(karu_config_set_option(stored_config, "GCS_NO_SIGN_REQUEST", "YES") == KARU_OK,
          "set anonymous stored-bytes reads");
    check(karu_client_create(stored_config, &stored_client) == KARU_OK,
          "create stored-bytes client");
    karu_config_free(stored_config);
    std::array<unsigned char, 29> stored{};
    check(fetch(stored_client, "gs://bucket/gzip-stored", 1000, stored) == KARU_OK,
          "GCS reads a gzip-stored object");
    check_bytes(stored, 1000, "GCS gzip-stored contents are the stored bytes");
    karu_locator* stored_object = nullptr;
    check(karu_resolve("gs://bucket/gzip-stored", &stored_object) == KARU_OK,
          "resolve gzip-stored object");
    check(karu_client_size(stored_client, stored_object, &size) == KARU_OK && size == 4096,
          "GCS size of a gzip-stored object is its stored size");
    karu_locator_free(stored_object);
    karu_client_free(stored_client);

    const karu_status decoded = fetch(client, base + "/bucket/gzip-stored", 0, stored);
    const std::string decoded_detail = karu_last_error();
    check(decoded == KARU_ERR_HTTP, "decoded response rejected");
    check(decoded_detail.find("decompressive transcoding") != std::string::npos,
          "decoded response explained");
    karu_locator* decoded_object = nullptr;
    check(karu_resolve((base + "/bucket/gzip-stored").c_str(), &decoded_object) == KARU_OK,
          "resolve decoded object");
    check(karu_client_size(client, decoded_object, &size) == KARU_ERR_HTTP,
          "decoded size rejected");
    karu_locator_free(decoded_object);
    check(fetch(client, base + "/transformed", 10, small) == KARU_ERR_HTTP,
          "transformed response rejected");

    karu_config* signed_config = nullptr;
    karu_client* signed_client = nullptr;
    check(karu_config_create_empty(&signed_config) == KARU_OK, "create signed config");
    check(karu_config_set_option(signed_config, "AWS_ACCESS_KEY_ID", "access") == KARU_OK,
          "set signed access key");
    check(karu_config_set_option(signed_config, "AWS_SECRET_ACCESS_KEY", "secret") == KARU_OK,
          "set signed secret");
    check(karu_config_set_option(signed_config, "AWS_S3_ENDPOINT", base.c_str()) == KARU_OK,
          "set signed endpoint");
    check(karu_client_create(signed_config, &signed_client) == KARU_OK, "create signed client");
    check(fetch(signed_client, "s3://bucket/signed-redirect", 0, small) == KARU_ERR_HTTP,
          "signed redirect not followed");
    check(fetch(signed_client, "s3://bucket/region", 0, small) == KARU_OK,
          "S3 region recovered from XML body");
    check(fetch(signed_client, "s3://late/region", 0, small) == KARU_OK,
          "S3 region recovered after a long XML message");
    check(fetch(signed_client, "s3://same/region", 0, small) == KARU_ERR_AUTH,
          "matching S3 region not retried");
    check(fetch(signed_client, "s3://bucket/bad-region", 0, small) == KARU_ERR_AUTH,
          "malformed S3 region ignored");
    {
        // The bucket's region is learned once, then used by other objects,
        // later batches and size probes of the same client.
        check(fetch(signed_client, "s3://regional/a", 0, small) == KARU_OK,
              "S3 bucket region learned");
        check(fetch(signed_client, "s3://regional/b", 16, small) == KARU_OK,
              "S3 bucket region reused by another object");
        karu_locator* regional = nullptr;
        std::uint64_t regional_size = 0;
        check(karu_resolve("s3://regional/c", &regional) == KARU_OK, "resolve regional object");
        check(karu_client_size(signed_client, regional, &regional_size) == KARU_OK,
              "S3 bucket region reused by a size probe");
        karu_locator_free(regional);
        std::array<unsigned char, 1> verdict{};
        check(fetch(client, base + "/regional-verdict", 0, verdict) == KARU_OK && verdict[0] == 1,
              "one misrouted request for the whole bucket");
    }
    karu_client_free(signed_client);
    karu_config_free(signed_config);

    struct RefreshCase {
        const char* root;
        const char* endpoint;
        karu_credentials_kind kind;
        const char* cache_prefix;
    };
    const std::array refresh_cases{
        RefreshCase{"s3://bucket", "AWS_S3_ENDPOINT", KARU_CREDENTIALS_AWS, "/vsis3/bucket/"},
        RefreshCase{"gs://bucket", "GCS_ENDPOINT", KARU_CREDENTIALS_GCS, "/vsigs/bucket/"},
        RefreshCase{"az://container", "AZURE_STORAGE_ENDPOINT", KARU_CREDENTIALS_AZURE,
                    "/vsiaz/container/"},
        RefreshCase{"source://account/product", "SOURCE_ENDPOINT", KARU_CREDENTIALS_SOURCE,
                    "/vsisource/account/product/"},
    };
    for (const RefreshCase& backend : refresh_cases) {
        karu_config* refresh_config = nullptr;
        karu_client* refresh_client = nullptr;
        RefreshState refresh_state{backend.kind, backend.cache_prefix};
        check(karu_config_create_empty(&refresh_config) == KARU_OK, "create refresh config");
        check(karu_config_set_option(refresh_config, backend.endpoint, base.c_str()) == KARU_OK,
              "set refresh endpoint");
        check(karu_config_set_credentials_provider(refresh_config, backend.kind,
                                                   refresh_credentials, &refresh_state,
                                                   nullptr) == KARU_OK,
              "set refresh provider");
        check(karu_client_create(refresh_config, &refresh_client) == KARU_OK,
              "create refresh client");
        check(fetch(refresh_client, std::string(backend.root) + "/credential-refresh", 0, small) ==
                  KARU_OK,
              "expired credentials refreshed once");
        check(refresh_state.calls == 2, "credential provider called twice");
        karu_client_free(refresh_client);
        karu_config_free(refresh_config);
    }

    karu_config* slow_credentials_config = nullptr;
    karu_client* slow_credentials_client = nullptr;
    SlowCredentialsState slow_credentials_state;
    check(karu_config_create_empty(&slow_credentials_config) == KARU_OK,
          "create slow credentials config");
    check(karu_config_set_option(slow_credentials_config, "GCS_ENDPOINT", base.c_str()) == KARU_OK,
          "set slow credentials endpoint");
    check(karu_config_set_option(slow_credentials_config, "KARU_CONCURRENCY", "4") == KARU_OK,
          "set slow credentials concurrency");
    check(karu_config_set_credentials_provider(slow_credentials_config, KARU_CREDENTIALS_GCS,
                                               slow_credentials, &slow_credentials_state,
                                               nullptr) == KARU_OK,
          "set slow credentials provider");
    check(karu_client_create(slow_credentials_config, &slow_credentials_client) == KARU_OK,
          "create slow credentials client");
    karu_config_free(slow_credentials_config);

    std::array<karu_locator*, 4> slow_locators{};
    std::array<std::array<unsigned char, 1>, 4> slow_buffers{};
    std::array<karu_req, 4> slow_requests{};
    for (std::size_t index = 0; index < slow_locators.size(); ++index) {
        const std::string uri = "gs://bucket/slow-credentials-" + std::to_string(index);
        check(karu_resolve(uri.c_str(), &slow_locators[index]) == KARU_OK,
              "resolve slow credential object");
        slow_requests[index] =
            karu_req{slow_locators[index], 0, 1, slow_buffers[index].data(), nullptr, nullptr};
    }
    karu_batch* slow_batch = nullptr;
    check(karu_client_submit(slow_credentials_client, slow_requests.data(), slow_requests.size(),
                             &slow_batch) == KARU_OK,
          "submit slow credential batch");
    const auto credentials_wait_started = std::chrono::steady_clock::now();
    while (slow_credentials_state.active.load(std::memory_order_relaxed) < 4 &&
           std::chrono::steady_clock::now() - credentials_wait_started < std::chrono::seconds(1)) {
        std::this_thread::yield();
    }
    const bool credentials_are_blocked =
        slow_credentials_state.active.load(std::memory_order_relaxed) == 4;
    check(credentials_are_blocked, "independent credential loads run concurrently");

    if (credentials_are_blocked) {
        started = std::chrono::steady_clock::now();
        check(fetch(slow_credentials_client, base + "/object", 0, small) == KARU_OK,
              "HTTP read bypasses cloud credential loading");
        elapsed = std::chrono::steady_clock::now() - started;
        check(elapsed < std::chrono::seconds(1),
              "slow credential providers do not block HTTP transport");
    }
    slow_credentials_state.release.store(true, std::memory_order_release);

    int slow_completions = 0;
    while (slow_batch != nullptr) {
        karu_done done{};
        const karu_status status = karu_batch_next(slow_batch, &done, -1);
        if (status == KARU_END)
            break;
        check(status == KARU_OK && done.status == KARU_OK, "slow credential batch completion");
        ++slow_completions;
    }
    check(slow_completions == 4, "all slow credential reads complete");
    karu_batch_free(slow_batch);
    for (karu_locator* locator : slow_locators)
        karu_locator_free(locator);
    karu_client_free(slow_credentials_client);

    std::array<unsigned char, 24> first{};
    std::array<unsigned char, 24> second{};
    const std::array<karu_req, 2> reads{{
        {object, 0, first.size(), first.data(), reinterpret_cast<void*>(1), nullptr},
        {object, first.size(), second.size(), second.data(), reinterpret_cast<void*>(2), nullptr},
    }};
    karu_batch* batch = nullptr;
    check(karu_client_submit(client, reads.data(), reads.size(), &batch) == KARU_OK,
          "submit coalesced batch");
    int completions = 0;
    while (batch != nullptr) {
        karu_done done{};
        const karu_status status = karu_batch_next(batch, &done, -1);
        if (status == KARU_END)
            break;
        check(status == KARU_OK && done.status == KARU_OK, "batch completion");
        ++completions;
    }
    check(completions == 2, "two batch completions");
    check_bytes(first, 0, "first coalesced contents");
    check_bytes(second, first.size(), "second coalesced contents");

    karu_batch_free(batch);

    karu_locator* separate_object = nullptr;
    check(karu_resolve((base + "/submit-separate").c_str(), &separate_object) == KARU_OK,
          "resolve per-submit fixture");
    std::array<unsigned char, 24> separate_first{};
    std::array<unsigned char, 24> separate_second{};
    const std::array<karu_req, 2> separate_reads{{
        {separate_object, 0, separate_first.size(), separate_first.data(), nullptr, nullptr},
        {separate_object, separate_first.size(), separate_second.size(), separate_second.data(),
         nullptr, nullptr},
    }};
    const karu_submit_options separate_options{sizeof(karu_submit_options), 0, KARU_INHERIT,
                                               KARU_INHERIT, KARU_INHERIT};
    batch = nullptr;
    check(karu_client_submit_with(client, separate_reads.data(), separate_reads.size(),
                                  &separate_options, &batch) == KARU_OK,
          "disable coalescing for one submit");
    check(drain_success(batch, "separate range completion") == 2, "both separate ranges complete");
    check_bytes(separate_first, 0, "first separate contents");
    check_bytes(separate_second, separate_first.size(), "second separate contents");
    karu_batch_free(batch);

    separate_first.fill(0);
    const karu_req separate_fetch{separate_object,       0,       separate_first.size(),
                                  separate_first.data(), nullptr, nullptr};
    check(karu_client_fetch_with(client, &separate_fetch, 1, &separate_options) == KARU_OK,
          "fetch with per-call options");
    check_bytes(separate_first, 0, "per-call fetch contents");
    karu_locator_free(separate_object);

    // Different subfile locators over one outer object must share the same
    // physical range plan. Submit them in reverse physical order so tags, not
    // completion order, are what associate each result with its caller.
    karu_config* window_config = nullptr;
    karu_client* window_client = nullptr;
    check(karu_config_create_empty(&window_config) == KARU_OK, "create subfile config");
    check(karu_config_set_option(window_config, "KARU_COALESCE_GAP", "0") == KARU_OK,
          "disable client-wide subfile coalescing");
    check(karu_config_set_option(window_config, "KARU_CONCURRENCY", "2") == KARU_OK,
          "set subfile concurrency");
    check(karu_config_set_option(window_config, "KARU_MAX_ATTEMPTS", "1") == KARU_OK,
          "set subfile attempts");
    check(karu_client_create(window_config, &window_client) == KARU_OK, "create subfile client");
    karu_config_free(window_config);

    karu_locator* earlier = nullptr;
    karu_locator* later = nullptr;
    const std::string outer = base + "/subfile-coalesced";
    check(karu_resolve(("/vsisubfile/100_100," + outer).c_str(), &earlier) == KARU_OK,
          "resolve earlier subfile");
    check(karu_resolve(("/vsisubfile/300_100," + outer).c_str(), &later) == KARU_OK,
          "resolve later subfile");

    std::array<unsigned char, 24> earlier_bytes{};
    std::array<unsigned char, 24> later_bytes{};
    const std::array<karu_req, 2> window_reads{{
        {later, 20, later_bytes.size(), later_bytes.data(), reinterpret_cast<void*>(2), nullptr},
        {earlier, 76, earlier_bytes.size(), earlier_bytes.data(), reinterpret_cast<void*>(1),
         nullptr},
    }};
    const karu_submit_options window_options{sizeof(karu_submit_options), 256, KARU_INHERIT,
                                             KARU_INHERIT, KARU_INHERIT};
    batch = nullptr;
    check(karu_client_submit_with(window_client, window_reads.data(), window_reads.size(),
                                  &window_options, &batch) == KARU_OK,
          "submit cross-subfile batch with local planner options");
    bool saw_earlier = false;
    bool saw_later = false;
    while (batch != nullptr) {
        karu_done done{};
        const karu_status status = karu_batch_next(batch, &done, -1);
        if (status == KARU_END)
            break;
        check(status == KARU_OK && done.status == KARU_OK, "cross-subfile batch completion");
        if (done.tag == reinterpret_cast<void*>(1))
            saw_earlier = true;
        else if (done.tag == reinterpret_cast<void*>(2))
            saw_later = true;
        else
            check(false, "cross-subfile completion tag");
    }
    check(saw_earlier && saw_later, "cross-subfile completion tags");
    check_bytes(earlier_bytes, 176, "earlier subfile contents");
    check_bytes(later_bytes, 320, "later subfile contents");
    karu_batch_free(batch);
    karu_locator_free(earlier);
    karu_locator_free(later);

    // One response is delivered in uneven chunks and must populate every
    // requested intersection, including duplicate and overlapping ranges,
    // without retaining the five-kilobyte hole.
    karu_locator* scatter_object = nullptr;
    check(karu_resolve((base + "/scatter-chunks").c_str(), &scatter_object) == KARU_OK,
          "resolve scatter fixture");
    std::array<unsigned char, 40000> scatter_first{};
    std::array<unsigned char, 40000> scatter_duplicate{};
    std::array<unsigned char, 35000> scatter_overlap{};
    std::array<unsigned char, 20000> scatter_final{};
    const std::array<karu_req, 4> scatter_reads{{
        {scatter_object, 1000, scatter_first.size(), scatter_first.data(), nullptr, nullptr},
        {scatter_object, 1000, scatter_duplicate.size(), scatter_duplicate.data(), nullptr,
         nullptr},
        {scatter_object, 20000, scatter_overlap.size(), scatter_overlap.data(), nullptr, nullptr},
        {scatter_object, 60000, scatter_final.size(), scatter_final.data(), nullptr, nullptr},
    }};
    const karu_submit_options scatter_options{sizeof(karu_submit_options), 8192, KARU_INHERIT,
                                              KARU_INHERIT, KARU_INHERIT};
    batch = nullptr;
    check(karu_client_submit_with(window_client, scatter_reads.data(), scatter_reads.size(),
                                  &scatter_options, &batch) == KARU_OK,
          "submit scattered range shapes");
    check(drain_success(batch, "scattered range completion") == 4, "all scattered ranges complete");
    check_bytes(scatter_first, 1000, "first scattered contents");
    check_bytes(scatter_duplicate, 1000, "duplicate scattered contents");
    check_bytes(scatter_overlap, 20000, "overlapping scattered contents");
    check_bytes(scatter_final, 60000, "final scattered contents");
    karu_batch_free(batch);
    karu_locator_free(scatter_object);

    karu_locator* ignored_scatter = nullptr;
    check(karu_resolve((base + "/ignore-range").c_str(), &ignored_scatter) == KARU_OK,
          "resolve ignored Range scatter fixture");
    std::array<unsigned char, 24> ignored_first{};
    std::array<unsigned char, 24> ignored_second{};
    const std::array<karu_req, 2> ignored_reads{{
        {ignored_scatter, 100, ignored_first.size(), ignored_first.data(), nullptr, nullptr},
        {ignored_scatter, 200, ignored_second.size(), ignored_second.data(), nullptr, nullptr},
    }};
    batch = nullptr;
    check(karu_client_submit_with(window_client, ignored_reads.data(), ignored_reads.size(),
                                  &scatter_options, &batch) == KARU_OK,
          "submit scattered ignored Range fallback");
    check(drain_success(batch, "scattered ignored Range completion") == 2,
          "both ignored Range parts complete");
    check_bytes(ignored_first, 100, "first ignored Range part");
    check_bytes(ignored_second, 200, "second ignored Range part");
    karu_batch_free(batch);
    karu_locator_free(ignored_scatter);

    karu_locator* retry_scatter = nullptr;
    check(karu_resolve((base + "/scatter-retry").c_str(), &retry_scatter) == KARU_OK,
          "resolve scatter retry fixture");
    std::array<unsigned char, 20> retry_first{};
    std::array<unsigned char, 20> retry_second{};
    const std::array<karu_req, 2> retry_reads{{
        {retry_scatter, 300, retry_first.size(), retry_first.data(), nullptr, nullptr},
        {retry_scatter, 360, retry_second.size(), retry_second.data(), nullptr, nullptr},
    }};
    batch = nullptr;
    check(karu_client_submit_with(client, retry_reads.data(), retry_reads.size(), &scatter_options,
                                  &batch) == KARU_OK,
          "submit scattered retry");
    check(drain_success(batch, "scattered retry completion") == 2, "both retry parts complete");
    check_bytes(retry_first, 300, "first retry part");
    check_bytes(retry_second, 360, "second retry part");
    karu_batch_free(batch);
    karu_locator_free(retry_scatter);

    std::array<unsigned char, 16> short_first{};
    std::array<unsigned char, 16> short_second{};
    const std::array<karu_req, 2> short_reads{{
        {object, 4080, short_first.size(), short_first.data(), reinterpret_cast<void*>(1), nullptr},
        {object, 4090, short_second.size(), short_second.data(), reinterpret_cast<void*>(2),
         nullptr},
    }};
    batch = nullptr;
    check(karu_client_submit_with(window_client, short_reads.data(), short_reads.size(),
                                  &scatter_options, &batch) == KARU_OK,
          "submit scattered short read");
    bool short_first_ok = false;
    bool short_second_clipped = false;
    for (;;) {
        karu_done done{};
        const karu_status status = karu_batch_next(batch, &done, -1);
        if (status == KARU_END)
            break;
        check(status == KARU_OK, "receive scattered short completion");
        if (done.tag == reinterpret_cast<void*>(1)) {
            short_first_ok = done.status == KARU_OK && done.got == short_first.size();
        } else if (done.tag == reinterpret_cast<void*>(2)) {
            short_second_clipped = done.status == KARU_ERR_RANGE && done.got == 6;
        }
    }
    check(short_first_ok, "complete part before object end");
    check(short_second_clipped, "partial part reports readable prefix");
    check_bytes(short_first, 4080, "complete short-read part contents");
    check_bytes(std::span(short_second).first(6), 4090, "partial short-read part contents");
    karu_batch_free(batch);

    // Prove cancellation while one coalesced HTTP transfer is active. The
    // loopback server exposes readiness only after seeing the expected merged
    // range, then deliberately holds that response open for four seconds.
    karu_locator* cancel_earlier = nullptr;
    karu_locator* cancel_later = nullptr;
    const std::string cancel_outer = base + "/cancel-coalesced";
    check(karu_resolve(("/vsisubfile/512_128," + cancel_outer).c_str(), &cancel_earlier) == KARU_OK,
          "resolve cancellable earlier subfile");
    check(karu_resolve(("/vsisubfile/768_128," + cancel_outer).c_str(), &cancel_later) == KARU_OK,
          "resolve cancellable later subfile");
    const std::array<karu_req, 2> cancel_reads{{
        {cancel_later, 0, 32, nullptr, reinterpret_cast<void*>(2), nullptr},
        {cancel_earlier, 64, 32, nullptr, reinterpret_cast<void*>(1), nullptr},
    }};
    batch = nullptr;
    check(karu_client_submit_with(window_client, cancel_reads.data(), cancel_reads.size(),
                                  &window_options, &batch) == KARU_OK,
          "submit cancellable coalesced batch");

    bool active = false;
    std::array<unsigned char, 1> readiness{};
    for (int attempt = 0; attempt < 100 && !active; ++attempt) {
        active = fetch(window_client, base + "/cancel-ready", 0, readiness) == KARU_OK;
        if (!active)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    check(active, "coalesced transfer became active");
    const auto cancel_at = std::chrono::steady_clock::now();
    karu_batch_free(batch);
    batch = nullptr;
    const auto cancel_time = std::chrono::steady_clock::now() - cancel_at;
    check(cancel_time < std::chrono::seconds(2), "active coalesced cancellation is prompt");

    karu_locator_free(cancel_earlier);
    karu_locator_free(cancel_later);
    karu_client_free(window_client);
    karu_locator_free(object);
    karu_client_free(client);
    return failures == 0 ? 0 : 1;
}
