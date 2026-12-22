// Responses that are wrong, incomplete or from another version of the object.
// Each case names a route of Handler.odd in tests/http_server.py.

#include "http_support.hpp"

#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#ifndef _WIN32
#include <sys/stat.h>
#endif

namespace karu::test {
namespace {

bool last_error_has(std::string_view text) {
    return std::string_view(karu_last_error()).find(text) != std::string_view::npos;
}

// The probe behind size, stat, read_ends and downloads.
void probe_responses(const std::string& base) {
    const TestClient client;
    std::array<unsigned char, 100> head{};
    std::array<unsigned char, 100> tail{};
    std::array<unsigned char, 5000> long_tail{};
    std::uint64_t size = 0;
    karu_object_info info{};

    check(read_ends(client, base + "/odd/two-ranges", head, {}, info) == KARU_ERR_HTTP,
          "a second, invalid Content-Range does not inherit the verdict of the first");
    check(size_of(client, base + "/odd/two-ranges", size) == KARU_ERR_HTTP,
          "size refuses a second, invalid Content-Range");
    check(fetch(client, base + "/odd/two-answers", 0, head) == KARU_ERR_HTTP &&
              size_of(client, base + "/odd/two-answers", size) == KARU_ERR_HTTP,
          "Content-Range headers that contradict each other are refused");
    check(fetch(client, base + "/odd/two-labels", 0, head) == KARU_ERR_HTTP &&
              size_of(client, base + "/odd/two-labels", size) == KARU_ERR_HTTP,
          "a 200 with contradicting Content-Range headers is refused");
    check(fetch(client, base + "/odd/unreadable-200", 0, head) == KARU_ERR_HTTP &&
              size_of(client, base + "/odd/unreadable-200", size) == KARU_ERR_HTTP,
          "a 200 with an unreadable Content-Range is refused");

    check(read_ends(client, base + "/odd/short-200", head, {}, info) == KARU_ERR_HTTP &&
              last_error_has("ended before the object"),
          "a 200 shorter than its announced size is not a complete head");
    check(read_ends(client, base + "/odd/short-200", {}, long_tail, info) == KARU_ERR_HTTP,
          "a 200 shorter than its announced size is not a complete tail");

    check(size_of(client, base + "/odd/partial-200", size) == KARU_ERR_HTTP &&
              last_error_has("HTTP 200 whose Content-Range is not the whole object"),
          "size refuses a 200 that carries part of the object");
    check(read_ends(client, base + "/odd/whole-200", head, tail, info) == KARU_OK &&
              info.size == 4096,
          "a 200 may state the Content-Range of the whole object");
    check_bytes(head, 0, "head of a 200 with a whole Content-Range");
    check_bytes(tail, 3996, "tail of a 200 with a whole Content-Range");
    const TestClient strict({{"KARU_RANGE_FALLBACK_LIMIT", "99"}});
    const std::string window = "/vsisubfile/100_50," + base + "/odd/whole-200";
    check(read_ends(strict, window, head, {}, info) == KARU_ERR_HTTP &&
              last_error_has("refusing to discard 100 bytes (limit 99)"),
          "a head that starts past the fallback limit needs a server that honors Range");
    check(size_of(client, base + "/odd/upper-units", size) == KARU_OK && size == 4096,
          "range units are case-insensitive");
    check(size_of(client, base + "/odd/moved", size) == KARU_OK && size == 4096,
          "the headers of a redirect do not describe the object");

    check(size_of(client, base + "/odd/echo-url", size) == KARU_ERR_AUTH &&
              !last_error_has("do-not-log") && last_error_has("<redacted>"),
          "a presigned URL echoed by the server is redacted from a size error");
}

void read_responses(const std::string& base) {
    const TestClient client({{"KARU_MAX_ATTEMPTS", "3"}});
    std::array<unsigned char, 50> bytes{};

    check(fetch(client, base + "/odd/partial-200", 100, bytes) == KARU_ERR_HTTP &&
              last_error_has("HTTP 200 whose Content-Range is not the whole object"),
          "a read refuses a 200 that carries part of the object");
    check(fetch(client, base + "/odd/whole-200", 100, bytes) == KARU_OK,
          "a read accepts a 200 with a whole Content-Range");
    check_bytes(bytes, 100, "contents of a 200 with a whole Content-Range");

    check(fetch(client, base + "/odd/empty-200", 0, bytes, "\"v1\"") == KARU_ERR_PRECONDITION,
          "an empty body does not skip the if_match check");
    check(fetch(client, base + "/odd/empty-200", 0, bytes) == KARU_ERR_RANGE,
          "an object that became empty ends before the range");

    std::uint64_t size = 0;
    check(fetch(client, "http://127.0.0.1:99999/object", 0, bytes) == KARU_ERR_URI &&
              size_of(client, "http://127.0.0.1:99999/object", size) == KARU_ERR_URI,
          "a URL that libcurl cannot parse is not a network error");

    check(fetch(client, base + "/odd/weak-v2", 0, bytes, "\"v1\"") == KARU_ERR_PRECONDITION,
          "a weak ETag of another version contradicts a pin");
    check(fetch(client, base + "/odd/weak-v1", 0, bytes, "\"v1\"") == KARU_OK,
          "a weakened ETag of the same version does not");

    check(fetch(client, base + "/odd/echo-url", 0, bytes) == KARU_ERR_AUTH &&
              !last_error_has("do-not-log") && last_error_has("<redacted>"),
          "a presigned URL echoed by the server is redacted from a read error");

    // The second response has no ETag, so the bytes kept from the first are dropped.
    std::array<unsigned char, 300> resumed{};
    check(fetch(client, base + "/resume/untagged", 100, resumed) == KARU_OK,
          "a read survives a retry answered without an ETag");
    check_bytes(resumed, 100, "contents after a retry answered without an ETag");
    std::array<unsigned char, 1> verdict{};
    check(fetch(client, base + "/resume-verdict/untagged", 0, verdict) == KARU_OK &&
              verdict[0] == 1,
          "a response without an ETag restarts the whole range unpinned");
}

// The deadline of a transfer covers its own attempts, not the wait for a free slot.
void deadline_starts_at_admission(const std::string& base) {
    const TestClient client({{"GCS_ENDPOINT", base},
                             {"GCS_NO_SIGN_REQUEST", "YES"},
                             {"KARU_CONCURRENCY", "1"},
                             {"KARU_REQUEST_TIMEOUT", "2"}});
    constexpr std::size_t count = 4;
    std::array<karu_locator*, count> locators{};
    std::array<std::array<unsigned char, 1>, count> bytes{};
    std::array<karu_req, count> reads{};
    for (std::size_t index = 0; index < count; ++index) {
        const std::string uri = "gs://bucket/odd/brief-" + std::to_string(index);
        check(karu_resolve(uri.c_str(), &locators[index]) == KARU_OK, "resolve queued object");
        reads[index] = {locators[index], 0, 1, bytes[index].data(), nullptr, nullptr};
    }
    check(karu_client_fetch(client, reads.data(), reads.size()) == KARU_OK,
          "a batch longer than the request timeout completes when each read is fast");
    for (karu_locator* locator : locators)
        karu_locator_free(locator);
}

karu_submit_options merged_reads() {
    karu_submit_options options = KARU_SUBMIT_OPTIONS_INIT;
    options.coalesce_gap = 1024;
    options.coalesce_amplification = 1024;
    return options;
}

// The first answer is cut after the first part and cannot be resumed.
void merged_read_restarts(const std::string& base) {
    const TestClient client;
    karu_locator* object = nullptr;
    check(karu_resolve((base + "/odd/torn").c_str(), &object) == KARU_OK, "resolve torn object");
    std::array<unsigned char, 20> first{};
    std::array<unsigned char, 20> second{};
    const std::array<karu_req, 2> reads{{
        {object, 100, first.size(), first.data(), nullptr, nullptr},
        {object, 180, second.size(), second.data(), nullptr, nullptr},
    }};
    const karu_submit_options options = merged_reads();
    karu_batch* batch = nullptr;
    check(karu_client_submit_with(client, reads.data(), reads.size(), &options, &batch) == KARU_OK,
          "submit the reads that are cut");
    check(drain_success(batch, "read after a restart") == 2, "both parts survive the restart");
    karu_batch_stats stats = KARU_BATCH_STATS_INIT;
    check(karu_batch_get_stats(batch, &stats) == KARU_OK && stats.transfers == 1 &&
              stats.retries == 1 && stats.resumed == 0,
          "one merged transfer restarted");
    check_bytes(first, 100, "the restart replaces a part that had arrived");
    check_bytes(second, 180, "the restart delivers the part that had not");
    karu_batch_free(batch);
    karu_locator_free(object);
}

void batch_freed_during_a_retry_wait(const std::string& base) {
    const auto started = std::chrono::steady_clock::now();
    {
        const TestClient client;
        karu_locator* object = nullptr;
        check(karu_resolve((base + "/odd/much-later").c_str(), &object) == KARU_OK,
              "resolve busy object");
        unsigned char byte = 0;
        const karu_req read{object, 0, 1, &byte, nullptr, nullptr};
        karu_batch* batch = nullptr;
        check(karu_client_submit(client, &read, 1, &batch) == KARU_OK, "submit a busy read");
        karu_batch_stats stats = KARU_BATCH_STATS_INIT;
        while (stats.throttled == 0 &&
               std::chrono::steady_clock::now() - started < std::chrono::seconds(10)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            check(karu_batch_get_stats(batch, &stats) == KARU_OK, "read the stats of a busy read");
        }
        check(stats.throttled == 1, "the read waits for its retry");
        karu_batch_free(batch);
        karu_locator_free(object);
    }
    check(std::chrono::steady_clock::now() - started < std::chrono::seconds(10),
          "a batch in a retry wait is freed at once");
}

void requests_in_flight(const std::string& base) {
    const TestClient client({{"KARU_CONCURRENCY", "3"}, {"KARU_COALESCE_GAP", "0"}});
    karu_locator* object = nullptr;
    check(karu_resolve((base + "/odd/gauge").c_str(), &object) == KARU_OK, "resolve gauge");
    std::array<unsigned char, 12> bytes{};
    std::array<karu_req, 12> reads{};
    for (std::size_t index = 0; index < reads.size(); ++index)
        reads[index] = {object, index * 100, 1, &bytes[index], nullptr, nullptr};
    check(karu_client_fetch(client, reads.data(), reads.size()) == KARU_OK, "read the gauge");
    std::array<unsigned char, 1> most{};
    check(fetch(client, base + "/odd/gauge-verdict", 0, most) == KARU_OK && most[0] == 3,
          "KARU_CONCURRENCY limits the requests in flight");
    karu_locator_free(object);
}

void downloads_of_one_version(const std::string& base) {
    const TestClient client;
    const ScratchDirectory scratch;
    const auto path = scratch / "out.bin";
    karu_download_options options = KARU_DOWNLOAD_OPTIONS_INIT;
    options.chunk_size = 1024;
    options.parallelism = 2;
    for (const std::string& uri :
         {base + "/odd/regrown", base + "/odd/regrown-whole", base + "/odd/regrown-unknown",
          "/vsisubfile/10_3000," + base + "/odd/regrown-window"}) {
        check(download(client, uri, path, options) == KARU_ERR_PRECONDITION &&
                  last_error_has("the object changed during the download"),
              "without an ETag, a size change fails the download");
        check(!std::filesystem::exists(path) && !has_temporary_for(path),
              "a mixed download is not published");
    }
    check(download(client, base + "/odd/short-200", path, options) == KARU_ERR_HTTP &&
              !std::filesystem::exists(path),
          "a truncated probe is not published");
}

void download_destinations(const std::string& base) {
    const TestClient client;
    const ScratchDirectory scratch;
    karu_download_options options = KARU_DOWNLOAD_OPTIONS_INIT;
    options.overwrite = 1;

    // The source does not exist, so an error about it means that it was asked for.
    const auto directory = scratch / "directory";
    std::filesystem::create_directory(directory);
    check(download(client, base + "/odd/none", directory, options) == KARU_ERR_IO &&
              std::filesystem::is_directory(directory),
          "a directory is refused before any request");
#ifndef _WIN32
    const auto pipe = scratch / "pipe";
    check(::mkfifo(pipe.c_str(), 0600) == 0, "create a pipe");
    check(download(client, base + "/odd/none", pipe, options) == KARU_ERR_IO &&
              std::filesystem::is_fifo(pipe),
          "a pipe is refused, not replaced");
    // 250 bytes is a valid name that leaves little room for a suffix.
    const auto long_name = scratch / std::string(250, 'n');
    check(download(client, base + "/object", long_name, options) == KARU_OK &&
              std::filesystem::file_size(long_name) == 4096 && !has_temporary_for(long_name),
          "a long destination name is downloaded");
#endif
}

struct Replacement {
    std::filesystem::path source;
    std::filesystem::path next;
};

int replace_source(void* data, std::uint64_t, std::uint64_t) {
    const auto& files = *static_cast<Replacement*>(data);
    // Windows keeps an open file in place, which serves the test as well.
    std::error_code ignored;
    std::filesystem::rename(files.next, files.source, ignored);
    return 1;
}

void local_source_replaced(const TestClient& client) {
    const ScratchDirectory scratch;
    Replacement files{scratch / "source.bin", scratch / "next.bin"};
    const std::string before(5000, 'a');
    std::ofstream(files.source, std::ios::binary) << before;
    std::ofstream(files.next, std::ios::binary) << std::string(5000, 'b');
    karu_download_options options = KARU_DOWNLOAD_OPTIONS_INIT;
    options.chunk_size = 1024;
    options.progress = replace_source;
    options.progress_user_data = &files;
    const auto copy = scratch / "copy.bin";
    check(download(client, files.source.string(), copy, options) == KARU_OK,
          "download a local file that is replaced midway");
    std::ifstream input(copy, std::ios::binary);
    const std::string copied((std::istreambuf_iterator<char>(input)), {});
    check(copied == before, "the copy holds one version of the local file");
}

} // namespace

void test_http_responses(const std::string& base) {
    probe_responses(base);
    read_responses(base);
    deadline_starts_at_admission(base);
    merged_read_restarts(base);
    batch_freed_during_a_retry_wait(base);
    requests_in_flight(base);
    downloads_of_one_version(base);
    download_destinations(base);
    local_source_replaced(TestClient());
}

} // namespace karu::test
