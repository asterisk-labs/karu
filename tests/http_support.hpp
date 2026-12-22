// Helpers shared by the end-to-end HTTP tests.
#ifndef KARU_HTTP_SUPPORT_HPP
#define KARU_HTTP_SUPPORT_HPP

#include "karu/karu.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace karu::test {

extern int failures;

void check(bool condition, const char* message);

// The byte tests/http_server.py serves at an offset of its objects.
[[nodiscard]] unsigned char expected_byte(std::size_t offset);
void check_bytes(std::span<const unsigned char> bytes, std::size_t offset, const char* message);

using Options = std::vector<std::pair<const char*, std::string>>;

// A client that owns nothing but its handle; reports any option it cannot set.
class TestClient {
  public:
    explicit TestClient(const Options& options = {});
    ~TestClient() { karu_client_free(client_); }
    TestClient(const TestClient&) = delete;
    TestClient& operator=(const TestClient&) = delete;
    operator karu_client*() const { return client_; }

  private:
    karu_client* client_ = nullptr;
};

[[nodiscard]] karu_status fetch(karu_client* client, const std::string& uri, std::uint64_t offset,
                                std::span<unsigned char> destination,
                                const char* if_match = nullptr);

struct CountedRead {
    karu_status status = KARU_OK;
    std::string detail;
    karu_batch_stats stats = KARU_BATCH_STATS_INIT;
};

// Read one range through a batch, keeping its counters.
[[nodiscard]] CountedRead fetch_counted(karu_client* client, const std::string& uri,
                                        std::uint64_t offset, std::span<unsigned char> destination);

int drain_success(karu_batch* batch, const char* message);

[[nodiscard]] karu_status read_ends(karu_client* client, const std::string& uri,
                                    std::span<unsigned char> head, std::span<unsigned char> tail,
                                    karu_object_info& info);
[[nodiscard]] karu_status size_of(karu_client* client, const std::string& uri, std::uint64_t& size);
[[nodiscard]] karu_status download(karu_client* client, const std::string& uri,
                                   const std::filesystem::path& destination,
                                   const karu_download_options& options);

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

[[nodiscard]] bool has_temporary_for(const std::filesystem::path& destination);

// Suites of the HTTP binary outside test_http.cpp.
void test_http_responses(const std::string& base);
void test_http_credentials(const std::string& base);

} // namespace karu::test

#endif
