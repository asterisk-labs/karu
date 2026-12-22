// Gives libcurl the input as the whole answer of a server, through a socket pair,
// so the header and body callbacks run as they do in a read.
#include "request_builder.hpp"
#include "runtime/probe.hpp"
#include "runtime/transport.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <curl/curl.h>
#include <memory>
#include <string_view>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

using namespace karu;

namespace {

constexpr std::uint64_t kOffset = 8;
constexpr std::size_t kLength = 32;

// Answers every connection of one handle with the same bytes.
class Server {
  public:
    explicit Server(std::string_view response) : response_(response) {}
    ~Server() {
        for (const int end : ends_)
            close(end);
    }
    Server(const Server&) = delete;
    Server& operator=(const Server&) = delete;

    [[nodiscard]] Easy client() {
        Easy easy(curl_easy_init());
        curl_easy_setopt(easy.get(), CURLOPT_OPENSOCKETFUNCTION, open);
        curl_easy_setopt(easy.get(), CURLOPT_OPENSOCKETDATA, this);
        curl_easy_setopt(easy.get(), CURLOPT_SOCKOPTFUNCTION, connected);
        return easy;
    }

  private:
    static curl_socket_t open(void* data, curlsocktype, curl_sockaddr*) {
        auto& server = *static_cast<Server*>(data);
        int ends[2];
        if (socketpair(AF_UNIX, SOCK_STREAM, 0, ends) != 0)
            return CURL_SOCKET_BAD;
        server.ends_.push_back(ends[1]);
        // Inputs are shorter than a socket buffer, so this never blocks.
        const auto size = static_cast<ssize_t>(server.response_.size());
        if (write(ends[1], server.response_.data(), server.response_.size()) != size)
            std::abort();
        shutdown(ends[1], SHUT_WR);
        return ends[0];
    }
    static int connected(void*, curl_socket_t, curlsocktype) {
        return CURL_SOCKOPT_ALREADY_CONNECTED;
    }

    std::string_view response_;
    std::vector<int> ends_;
};

const ClientOptions& options() {
    static const ClientOptions value{.max_attempts = 1, .request_timeout_seconds = 2};
    return value;
}

RequestBuilder& requests() {
    static RequestBuilder value(ConfigBuilder(false).freeze().value());
    return value;
}

const std::shared_ptr<const Locator>& object() {
    static const std::shared_ptr<const Locator> value =
        std::make_shared<Locator>(resolve("http://127.0.0.1/object").value());
    return value;
}

void probe(std::string_view response, const transport::ByteRange& range) {
    Server server(response);
    const Easy easy = server.client();
    std::vector<std::byte> destination(static_cast<std::size_t>(range.length));
    const auto reply = transport::get_range(*object(), easy.get(), nullptr, requests(), options(),
                                            range, destination);
    if (reply && reply->got > range.length)
        std::abort();
}

void read(std::string_view response, bool merged) {
    Server server(response);
    BatchCore batch;
    std::vector<std::byte> first(merged ? 4 : kLength);
    std::vector<std::byte> second(8);
    Transfer transfer;
    transfer.batch = &batch;
    transfer.locator = object();
    transfer.offset = kOffset;
    transfer.length = kLength;
    transfer.parts.push_back({0, first.size(), first.data(), nullptr, {}});
    if (merged) {
        transfer.scattered = true;
        transfer.parts.push_back(
            {kLength - second.size(), second.size(), second.data(), nullptr, {}});
    }
    transfer.exchange = std::make_unique<HttpExchange>();
    HttpExchange& exchange = *transfer.exchange;
    exchange.deadline.start(options().request_timeout_seconds);
    exchange.buffers = std::make_unique<HttpBuffers>();
    if (!transport::ensure_sink(transfer))
        return;
    auto request = requests().prepare(*object(), kOffset, kLength);
    if (!request)
        std::abort();
    exchange.request_url = request->url;
    exchange.request_range = request->range;
    exchange.http = std::make_unique<HttpRequestOptions>(request->http);
    transfer.easy = server.client();
    if (!transport::configure(transfer, nullptr, options()))
        std::abort();
    const CURLcode code = curl_easy_perform(transfer.easy.get());
    transport::finish_response(transfer);
    if (transfer.received > kLength)
        std::abort();
    if (!transport::succeeded(transfer, code)) {
        static_cast<void>(transport::failure(transfer, code));
        if (transport::retryable(transfer, code))
            transport::plan_resume(transfer);
    }
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    static const CURLcode ready = curl_global_init(CURL_GLOBAL_DEFAULT);
    if (ready != CURLE_OK)
        return 0;
    const std::string_view response(reinterpret_cast<const char*>(data),
                                    std::min<std::size_t>(size, 4096));
    probe(response, {.first = kOffset, .length = kLength});
    probe(response, {.first = 0, .length = kLength, .suffix = true});
    read(response, false);
    read(response, true);
    return 0;
}
