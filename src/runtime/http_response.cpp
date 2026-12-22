#include "http_response.hpp"

#include "../text.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstring>
#include <limits>
#include <optional>

namespace karu::transport {
namespace detail {

constexpr std::size_t kErrorSummaryLimit = 200;
constexpr int kMaximumRetryAfterSeconds = 60;

std::string_view coding(std::string_view value) noexcept {
    return value.empty() ? std::string_view("identity") : value;
}

bool same_coding(std::string_view left, std::string_view right) noexcept {
    return ascii_iequal(coding(left), coding(right));
}

std::string summarize(std::string_view body) {
    std::string result;
    result.reserve(std::min(body.size(), kErrorSummaryLimit));
    bool pending_space = false;
    for (const char character : body) {
        const auto byte = static_cast<unsigned char>(character);
        if (byte <= ' ') {
            pending_space = true;
            continue;
        }
        // Stop before a UTF-8 sequence that would not fit whole.
        const std::size_t sequence = byte >= 0xf0 ? 4 : byte >= 0xe0 ? 3 : byte >= 0xc0 ? 2 : 1;
        const std::size_t space = pending_space && !result.empty() ? 1 : 0;
        if (result.size() + space + sequence > kErrorSummaryLimit)
            break;
        if (space != 0)
            result.push_back(' ');
        pending_space = false;
        result.push_back(character);
    }
    return result;
}

karu_status status_for_http(long status) noexcept {
    if (status == 401 || status == 403)
        return KARU_ERR_AUTH;
    if (status == 404)
        return KARU_ERR_NOT_FOUND;
    if (status == 412)
        return KARU_ERR_PRECONDITION;
    if (status == 416)
        return KARU_ERR_RANGE;
    return KARU_ERR_HTTP;
}

bool transient(CURLcode code, long status) noexcept {
    switch (code) {
    case CURLE_OPERATION_TIMEDOUT:
    case CURLE_COULDNT_CONNECT:
    case CURLE_COULDNT_RESOLVE_HOST:
    case CURLE_GOT_NOTHING:
    case CURLE_SEND_ERROR:
    case CURLE_RECV_ERROR:
    case CURLE_PARTIAL_FILE:
    case CURLE_SSL_CONNECT_ERROR:
    case CURLE_HTTP2:
    case CURLE_HTTP2_STREAM:
        return true;
    default:
        // 501 and 505 refuse the request itself, and a retry sends the same one.
        return status == 408 || status == 425 || status == 429 ||
               (status >= 500 && status < 600 && status != 501 && status != 505);
    }
}

std::string s3_region(std::string_view body) {
    constexpr std::string_view open = "<Region>";
    constexpr std::string_view close = "</Region>";
    const std::size_t first = body.find(open);
    if (first == std::string_view::npos)
        return {};
    const std::size_t begin = first + open.size();
    const std::size_t end = body.find(close, begin);
    return end == std::string_view::npos ? std::string{}
                                         : std::string(body.substr(begin, end - begin));
}

namespace {

std::optional<std::uint64_t> parse_u64(std::string_view text) noexcept {
    std::uint64_t value = 0;
    const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
    if (result.ec != std::errc{} || result.ptr != text.data() + text.size())
        return std::nullopt;
    return value;
}

// Range units are case-insensitive.
bool remove_bytes_unit(std::string_view& value) noexcept {
    constexpr std::string_view unit = "bytes ";
    if (!ascii_iequal(value.substr(0, unit.size()), unit))
        return false;
    value.remove_prefix(unit.size());
    return true;
}

} // namespace

std::optional<ContentRange> parse_content_range(std::string_view value) noexcept {
    if (!remove_bytes_unit(value))
        return std::nullopt;
    const auto dash = value.find('-');
    const auto slash = value.find('/');
    if (dash == std::string_view::npos || slash == std::string_view::npos || dash > slash)
        return std::nullopt;
    const auto first = parse_u64(value.substr(0, dash));
    const auto last = parse_u64(value.substr(dash + 1, slash - dash - 1));
    if (!first || !last || *last < *first)
        return std::nullopt;
    const std::string_view total_text = value.substr(slash + 1);
    if (total_text == "*")
        return ContentRange{*first, *last, std::nullopt};
    const auto total = parse_u64(total_text);
    if (!total || *last >= *total)
        return std::nullopt;
    return ContentRange{*first, *last, total};
}

std::optional<std::uint64_t> parse_unsatisfied_content_range(std::string_view value) noexcept {
    if (!remove_bytes_unit(value) || !value.starts_with("*/"))
        return std::nullopt;
    return parse_u64(value.substr(2));
}

bool answers(const Transfer& transfer) noexcept {
    const auto& range = transfer.exchange->content_range;
    if (!range || range->first != transfer.offset + transfer.exchange->resumed)
        return false;
    const std::uint64_t requested_last = transfer.offset + transfer.length - 1;
    return range->last == requested_last ||
           (range->last < requested_last && range->total && range->last + 1 == *range->total);
}

bool mislabelled_partial(long status, const std::optional<ContentRange>& range) noexcept {
    return status == 200 && range &&
           (range->first != 0 || !range->total || range->last + 1 != *range->total);
}

bool is_strong_etag(std::string_view value) noexcept {
    if (value.size() < 2 || value.front() != '"' || value.back() != '"')
        return false;
    value.remove_prefix(1);
    value.remove_suffix(1);
    return std::ranges::all_of(value,
                               [](unsigned char c) { return c >= 0x21 && c != '"' && c != 0x7f; });
}

std::string_view strong_etag(std::string_view value) noexcept {
    return is_strong_etag(value) ? value : std::string_view{};
}

bool contradicts_pin(std::string_view etag, std::string_view pin) noexcept {
    if (etag.starts_with("W/"))
        etag.remove_prefix(2);
    return is_strong_etag(pin) && is_strong_etag(etag) && etag != pin;
}

std::string curl_message(const char* detail, CURLcode code) {
    return redact_urls(detail[0] != '\0' ? detail : curl_easy_strerror(code));
}

std::string http_error(long status, std::string_view body) {
    std::string message = concat(": HTTP ", status);
    if (const std::string summary = summarize(redact_urls(body)); !summary.empty())
        message += ": " + summary;
    return message;
}

bool credentials_expired(Backend backend, long status, std::string_view body) noexcept {
    if (status == 401 &&
        (backend == Backend::Gcs || backend == Backend::Azure || backend == Backend::Source)) {
        return true;
    }
    // Azure answers 403 to an expired SAS token.
    if (backend == Backend::Azure)
        return status == 403 && body.contains("<Code>AuthenticationFailed</Code>");
    // AWS answers 400 to an expired token, and other S3 servers 403.
    if ((status != 400 && status != 403) ||
        (backend != Backend::S3 && backend != Backend::Source)) {
        return false;
    }
    return body.contains("<Code>ExpiredToken</Code>") ||
           body.contains("<Code>InvalidToken</Code>") ||
           body.contains("<Code>RequestExpired</Code>");
}

bool credentials_expired(const Transfer& transfer) noexcept {
    return credentials_expired(transfer.locator->resolved.backend, transfer.exchange->http_status,
                               std::string_view(transfer.exchange->http_buffers->error_body.data(),
                                                transfer.exchange->error_body_size));
}

int retry_after_seconds(std::string_view value, std::time_t now) noexcept {
    std::int64_t seconds = 0;
    const auto parsed = std::from_chars(value.data(), value.data() + value.size(), seconds);
    if (parsed.ec == std::errc{} && parsed.ptr == value.data() + value.size()) {
        if (seconds <= 0)
            return 0;
        return static_cast<int>(std::min<std::int64_t>(seconds, std::numeric_limits<int>::max()));
    }

    std::array<char, 128> copy{};
    if (value.size() >= copy.size())
        return 0;
    std::memcpy(copy.data(), value.data(), value.size());
    const std::time_t when = curl_getdate(copy.data(), nullptr);
    if (when == static_cast<std::time_t>(-1) || when <= now)
        return 0;
    const auto delay = static_cast<std::int64_t>(when - now);
    return static_cast<int>(std::min<std::int64_t>(delay, std::numeric_limits<int>::max()));
}

std::chrono::milliseconds retry_delay(int attempt, int retry_after, std::mt19937& random) {
    const int requested = std::clamp(retry_after, 0, kMaximumRetryAfterSeconds);
    if (requested > 0) {
        std::uniform_int_distribution<int> jitter(0, 1000);
        return std::chrono::seconds(requested) + std::chrono::milliseconds(jitter(random));
    }
    const int base = 100 << std::clamp(attempt, 0, 6);
    std::uniform_int_distribution<int> jitter(0, base);
    return std::chrono::milliseconds(base + jitter(random));
}

bool transformed(const EncodingHeaders& encoding) noexcept {
    return encoding.transformation_warning ||
           (!encoding.stored.empty() && !same_coding(encoding.content, encoding.stored));
}

std::string transformation_detail(std::string_view url, const EncodingHeaders& encoding) {
    if (!encoding.stored.empty() && encoding.content.empty()) {
        return concat(url, ": the server decoded an object stored with Content-Encoding ",
                      encoding.stored,
                      " (GCS decompressive transcoding), so the body is not the stored bytes; "
                      "read it through gs://");
    }
    if (!encoding.stored.empty() && !same_coding(encoding.content, encoding.stored)) {
        return concat(url, ": the server sent Content-Encoding ", encoding.content,
                      " for an object stored as ", coding(encoding.stored),
                      ", so the body is not the stored bytes");
    }
    return concat(url, ": the response carries Warning 214 (transformation applied), so the "
                       "body is not the stored bytes");
}

// A 206 body that ended cleanly before its Content-Range did. It is retried
// like a connection cut short (CURLE_PARTIAL_FILE).
bool short_partial_body(const Transfer& transfer, CURLcode code) noexcept {
    return code == CURLE_OK && transfer.exchange->accepted &&
           transfer.exchange->http_status == 206 &&
           transfer.received - transfer.exchange->resumed <
               transfer.exchange->content_range->length();
}

} // namespace detail

bool succeeded(const Transfer& transfer, CURLcode code) noexcept {
    const bool transport_ok = code == CURLE_OK || transfer.exchange->satisfied;
    // Only 200 and 206 carry the object's bytes at known offsets.
    if (!transport_ok ||
        (transfer.exchange->http_status != 200 && transfer.exchange->http_status != 206))
        return false;
    if (!transfer.exchange->accepted)
        return false;
    return transfer.exchange->http_status == 200 ||
           transfer.received - transfer.exchange->resumed ==
               transfer.exchange->content_range->length();
}

bool retryable(const Transfer& transfer, CURLcode code) noexcept {
    if (transfer.exchange->out_of_memory)
        return false;
    if (detail::transient(code, transfer.exchange->http_status) ||
        detail::short_partial_body(transfer, code))
        return true;
    // Karu may restart on a new version, but must honor a caller's if_match.
    if (transfer.if_match.empty() &&
        (transfer.exchange->version_changed ||
         (transfer.exchange->http_status == 412 && !transfer.exchange->resume_etag.empty()))) {
        return true;
    }
    const std::string_view body(transfer.exchange->http_buffers->error_body.data(),
                                transfer.exchange->error_body_size);
    return transfer.exchange->http_status == 400 &&
           body.find("RequestTimeout") != std::string_view::npos;
}

bool unreachable(CURLcode code) noexcept {
    return code == CURLE_COULDNT_RESOLVE_HOST || code == CURLE_COULDNT_CONNECT;
}

Failure failure(const Transfer& transfer, CURLcode code) {
    const std::string url = redact_url(transfer.url());
    if (transfer.exchange->out_of_memory)
        return {KARU_ERR_NOMEM, concat(url, ": out of memory reading the response")};
    if (transfer.exchange->redirect_blocked) {
        return {KARU_ERR_HTTP,
                concat(url, ": cross-origin redirect blocked because KARU_HTTP_HEADERS is set")};
    }
    if (transfer.exchange->http_status >= 200 && transfer.exchange->http_status < 300 &&
        detail::transformed(transfer.exchange->encoding)) {
        return {KARU_ERR_HTTP, detail::transformation_detail(url, transfer.exchange->encoding)};
    }
    if (transfer.exchange->http_status >= 200 && transfer.exchange->http_status < 300 &&
        transfer.exchange->http_status != 200 && transfer.exchange->http_status != 206) {
        return {KARU_ERR_HTTP, concat(url, ": unexpected HTTP ", transfer.exchange->http_status,
                                      " response to a range request")};
    }
    if (transfer.exchange->size_changed) {
        return {KARU_ERR_PRECONDITION,
                concat(url,
                       ": the object changed during the download, the server no longer reports ",
                       *transfer.object_size, " bytes")};
    }
    if (transfer.exchange->version_changed && !transfer.if_match.empty()) {
        return {KARU_ERR_PRECONDITION, concat(url, ": the server ignored If-Match and sent ETag ",
                                              transfer.exchange->response_etag,
                                              ", so the object no longer matches if_match")};
    }
    if (transfer.exchange->version_changed ||
        (transfer.exchange->http_status == 412 && transfer.if_match.empty() &&
         !transfer.exchange->resume_etag.empty())) {
        return {KARU_ERR_HTTP,
                concat(url, ": the object changed while an interrupted read was being resumed")};
    }
    if (transfer.exchange->range_fallback_rejected) {
        return {KARU_ERR_HTTP,
                concat(url, ": server ignored Range; refusing to discard ", transfer.offset,
                       " bytes (limit ", transfer.exchange->range_fallback_limit, ")")};
    }
    if (detail::mislabelled_partial(transfer.exchange->http_status,
                                    transfer.exchange->content_range)) {
        return {KARU_ERR_HTTP, concat(url, ": HTTP 200 with the Content-Range of a partial body")};
    }
    if (transfer.exchange->http_status == 206 && !detail::answers(transfer)) {
        const std::uint64_t requested_first = transfer.offset + transfer.exchange->resumed;
        const std::uint64_t requested_end = transfer.offset + transfer.length - 1;
        if (!transfer.exchange->content_range_seen) {
            return {KARU_ERR_HTTP, concat(url, ": missing Content-Range for requested [",
                                          requested_first, ", ", requested_end, "]")};
        }
        if (!transfer.exchange->content_range) {
            return {KARU_ERR_HTTP, concat(url, ": malformed Content-Range for requested [",
                                          requested_first, ", ", requested_end, "]")};
        }
        return {KARU_ERR_HTTP,
                concat(url, ": Content-Range [", transfer.exchange->content_range->first, ", ",
                       transfer.exchange->content_range->last, "] does not satisfy requested [",
                       requested_first, ", ", requested_end, "]")};
    }
    if (transfer.exchange->http_status == 206 &&
        (code == CURLE_OK || transfer.exchange->satisfied)) {
        const std::uint64_t got = transfer.received - transfer.exchange->resumed;
        const std::uint64_t announced = transfer.exchange->content_range->length();
        if (got < announced) {
            return {KARU_ERR_NETWORK,
                    concat(url, ": body has ", got, " bytes, Content-Range announced ", announced)};
        }
        if (got > announced) {
            return {KARU_ERR_HTTP, concat(url, ": body exceeds the ", announced,
                                          " bytes announced by Content-Range")};
        }
    }
    const std::string message =
        detail::curl_message(transfer.exchange->http_buffers->error.data(), code);
    if (code != CURLE_OK && transfer.exchange->http_status >= 300 &&
        transfer.exchange->http_status < 400 && transfer.exchange->http->follow_redirects) {
        return {KARU_ERR_NETWORK, concat(url, ": ", message)};
    }
    if (transfer.exchange->http_status >= 300) {
        const std::string_view body(transfer.exchange->http_buffers->error_body.data(),
                                    transfer.exchange->error_body_size);
        return {detail::status_for_http(transfer.exchange->http_status),
                url + detail::http_error(transfer.exchange->http_status, body)};
    }
    return {code == CURLE_URL_MALFORMAT ? KARU_ERR_URI : KARU_ERR_NETWORK,
            concat(url, ": ", message)};
}

} // namespace karu::transport
