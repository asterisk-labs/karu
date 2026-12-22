#ifndef KARU_TRANSFER_HPP
#define KARU_TRANSFER_HPP

#include "../buffer.hpp"
#include "../locator.hpp"
#include "../request.hpp"
#include "batch.hpp"
#include "curl_types.hpp"
#include "deadline.hpp"

#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <curl/curl.h>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace karu {

inline constexpr std::size_t kErrorBodyCapacity = 4u << 10;

struct Request {
    const Locator* locator = nullptr;
    std::uint64_t offset = 0;
    std::uint64_t length = 0;
    void* buffer = nullptr;
    void* tag = nullptr;
    std::string if_match;
    // Set by downloads: every response must describe an object of this size.
    std::optional<std::uint64_t> object_size = std::nullopt;
};

struct Part {
    std::uint64_t relative_offset = 0;
    std::uint64_t length = 0;
    void* buffer = nullptr;
    void* tag = nullptr;
    OwnedBuffer owned_buffer;
};

// A transformed body may no longer use the stored object's byte offsets.
struct EncodingHeaders {
    std::string content;
    std::string stored;
    bool transformation_warning = false;
};

// The bytes a 206 carries, and the object's size when the server knows it.
struct ContentRange {
    std::uint64_t first = 0;
    std::uint64_t last = 0;
    std::optional<std::uint64_t> total;

    [[nodiscard]] std::uint64_t length() const noexcept { return last - first + 1; }
};

struct HttpBuffers {
    std::array<char, kErrorBodyCapacity> error_body{};
    std::array<char, CURL_ERROR_SIZE> error{};
};

// Request and response state that only HTTP transfers use. Local reads never
// allocate it, so a batch of local ranges costs a fraction of the memory.
struct HttpExchange {
    // Rebuilt for every attempt after the byte range is known. This keeps
    // renewable credentials and signatures out of the locator.
    std::string request_url;
    std::string request_range;
    std::vector<std::pair<std::string, std::string>> request_headers;
    std::unique_ptr<HttpRequestOptions> http;
    std::string region_hint;
    ResolvedCredentials credentials;
    bool credentials_ready = false;

    // Keep partial data only when a strong ETag pins it to one version.
    // resumed counts bytes retained; resume_etag supplies the pin when the
    // caller gave none. version_changed marks a mismatched response ETag, and
    // size_changed an object that no longer has the size a download started with.
    std::uint64_t resumed = 0;
    std::string resume_etag;
    // As received, weak or strong.
    std::string response_etag;
    bool version_changed = false;
    bool size_changed = false;

    std::uint64_t skip = 0;
    std::int64_t body_length = -1;
    std::uint64_t consume = 0;
    bool satisfied = false;
    // accepted is the verdict of accept_body(), once body_checked is set.
    bool body_checked = false;
    bool accepted = false;
    long http_status = 0;
    bool out_of_memory = false;
    bool redirect_blocked = false;
    // The last Content-Range header; empty when it was malformed.
    bool content_range_seen = false;
    std::optional<ContentRange> content_range;
    std::uint64_t range_fallback_limit = 0;
    bool range_fallback_rejected = false;
    EncodingHeaders encoding{};
    std::string response_region;
    bool region_retried = false;
    bool credentials_retried = false;
    int attempt = 0;
    // Attempts that failed to resolve the host or to connect to it.
    int unreachable_attempts = 0;
    RequestDeadline deadline;
    RequestDeadline::Clock::time_point lookup_started;

    int retry_after = 0;
    std::size_t error_body_size = 0;
    std::uint64_t error_body_received = 0;
    std::unique_ptr<HttpBuffers> http_buffers;
};

struct Transfer {
    BatchCore* batch = nullptr;
    std::shared_ptr<const Locator> locator;
    std::uint64_t offset = 0;
    std::uint64_t length = 0;
    std::vector<Part> parts;
    std::string if_match;
    std::optional<std::uint64_t> object_size;

    bool scattered = false;
    std::byte* sink = nullptr;
    std::vector<std::byte> scratch;
    std::size_t scatter_cursor = 0;
    std::uint64_t received = 0;

    // Set by the planner for every backend except local files.
    std::unique_ptr<HttpExchange> exchange;

    Easy easy;
    Slist headers;
    // The host's addresses from HostResolver, for CURLOPT_RESOLVE.
    Slist resolve;

    [[nodiscard]] const std::string& url() const noexcept {
        assert(exchange);
        return exchange->request_url;
    }
};

} // namespace karu

#endif
