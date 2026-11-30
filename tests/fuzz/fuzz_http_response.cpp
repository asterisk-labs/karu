#include "runtime/http_response.hpp"

#include <cstddef>
#include <cstdint>
#include <string_view>

using namespace karu::transport;

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    const std::string_view text(reinterpret_cast<const char*>(data), size);
    std::uint64_t first = 0;
    std::uint64_t last = 0;
    std::uint64_t total = 0;
    bool have_total = false;
    static_cast<void>(detail::parse_content_range(text, first, last, total, have_total));
    static_cast<void>(detail::parse_unsatisfied_content_range(text, total));
    static_cast<void>(detail::is_strong_etag(text));
    static_cast<void>(detail::retry_after_seconds(text, 1'700'000'000));
    static_cast<void>(detail::s3_region(text));
    static_cast<void>(detail::summarize(text));
    static_cast<void>(detail::credentials_expired(karu::Backend::S3, 403, text));
    return 0;
}
