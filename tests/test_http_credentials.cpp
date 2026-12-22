// Reads that wait for their credentials, against tests/http_server.py.
#include "http_support.hpp"
#include "karu/karu.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace karu::test {
namespace {

using Clock = std::chrono::steady_clock;

struct LocatorDeleter {
    void operator()(karu_locator* locator) const noexcept { karu_locator_free(locator); }
};
using LocatorPtr = std::unique_ptr<karu_locator, LocatorDeleter>;

LocatorPtr resolve(const std::string& uri) {
    karu_locator* locator = nullptr;
    check(karu_resolve(uri.c_str(), &locator) == KARU_OK, "resolve a cloud object");
    return LocatorPtr(locator);
}

// Holds the lookups of paths with "slow" in them until released.
struct Gate {
    std::atomic<int> waiting{0};
    std::atomic<bool> open{false};
};

karu_status gated_credentials(void* data, karu_credentials_kind, const char* path,
                              karu_credentials* out) {
    auto& gate = *static_cast<Gate*>(data);
    if (std::string_view(path).contains("slow")) {
        gate.waiting.fetch_add(1);
        const auto give_up = Clock::now() + std::chrono::seconds(10);
        while (!gate.open.load() && Clock::now() < give_up)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    out->bearer_token = "token";
    return KARU_OK;
}

class GatedClient {
  public:
    GatedClient(const std::string& base, Gate& gate, const char* timeout = "20") {
        karu_config* config = nullptr;
        check(karu_config_create_empty(&config) == KARU_OK &&
                  karu_config_set_option(config, "GCS_ENDPOINT", base.c_str()) == KARU_OK &&
                  karu_config_set_option(config, "KARU_REQUEST_TIMEOUT", timeout) == KARU_OK &&
                  karu_config_set_credentials_provider(
                      config, KARU_CREDENTIALS_GCS, gated_credentials, &gate, nullptr) == KARU_OK &&
                  karu_client_create(config, &client_) == KARU_OK,
              "create a client with a credential provider");
        karu_config_free(config);
    }
    ~GatedClient() { karu_client_free(client_); }
    GatedClient(const GatedClient&) = delete;
    GatedClient& operator=(const GatedClient&) = delete;
    operator karu_client*() const { return client_; }

  private:
    karu_client* client_ = nullptr;
};

void wait_for_lookup(const Gate& gate) {
    const auto give_up = Clock::now() + std::chrono::seconds(5);
    while (gate.waiting.load() == 0 && Clock::now() < give_up)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    check(gate.waiting.load() == 1, "one lookup is running");
}

void shared_lookup(const std::string& base) {
    Gate gate;
    const GatedClient client(base, gate);
    const LocatorPtr slow = resolve("gs://bucket/slow");

    // More transfers than credential workers, all for the same credentials.
    std::array<std::array<unsigned char, 16>, 12> buffers{};
    std::vector<karu_req> requests;
    for (std::size_t index = 0; index < buffers.size(); ++index) {
        requests.push_back({slow.get(), index * 256, buffers[index].size(), buffers[index].data(),
                            nullptr, nullptr});
    }
    karu_submit_options separate = KARU_SUBMIT_OPTIONS_INIT;
    separate.coalesce_gap = 0;
    karu_batch* batch = nullptr;
    karu_batch* abandoned = nullptr;
    check(karu_client_submit_with(client, requests.data(), requests.size(), &separate, &batch) ==
              KARU_OK,
          "submit reads that share a lookup");
    wait_for_lookup(gate);
    check(karu_client_submit_with(client, requests.data(), requests.size(), &separate,
                                  &abandoned) == KARU_OK,
          "submit a second batch that waits for it");

    std::array<unsigned char, 16> other{};
    auto started = Clock::now();
    check(fetch(client, "gs://bucket/fast", 0, other) == KARU_OK &&
              Clock::now() - started < std::chrono::seconds(5),
          "a slow lookup leaves the other workers free");

    // The lookup belongs to no batch, so a batch that waits for it can go.
    started = Clock::now();
    karu_batch_free(abandoned);
    check(Clock::now() - started < std::chrono::seconds(5) && !gate.open.load(),
          "a batch waiting for a lookup is freed at once");

    gate.open.store(true);
    check(drain_success(batch, "read after a shared lookup") == 12, "every waiting read is served");
    karu_batch_free(batch);
    for (std::size_t index = 0; index < buffers.size(); ++index)
        check_bytes(buffers[index], index * 256, "bytes after a shared lookup");
    check(gate.waiting.load() == 1, "the waiting reads made no lookup of their own");
}

void lookup_counts_towards_the_timeout(const std::string& base) {
    Gate gate;
    const GatedClient client(base, gate, "1");
    std::thread release([&] {
        wait_for_lookup(gate);
        std::this_thread::sleep_for(std::chrono::milliseconds(1200));
        gate.open.store(true);
    });
    std::array<unsigned char, 16> bytes{};
    check(fetch(client, "gs://bucket/slow", 0, bytes) == KARU_TIMEOUT,
          "a credential lookup counts towards the request timeout");
    release.join();
}

// Objects of one bucket share a lookup, but each error names its own object.
void shared_failure(const std::string& base) {
    const ScratchDirectory scratch;
    const auto profile = scratch / "config";
    std::ofstream(profile) << "[default]\ncredential_process = exit 3\n";
    const TestClient client({{"AWS_S3_ENDPOINT", base},
                             {"AWS_REGION", "us-east-1"},
                             {"AWS_CONFIG_FILE", profile.string()}});
    std::array<LocatorPtr, 4> locators;
    std::array<unsigned char, 4> bytes{};
    std::array<karu_req, 4> requests{};
    for (std::size_t index = 0; index < requests.size(); ++index) {
        locators[index] = resolve("s3://bucket/object-" + std::to_string(index));
        requests[index] = {locators[index].get(), 0, 1, &bytes[index], &requests[index], nullptr};
    }
    karu_batch* batch = nullptr;
    check(karu_client_submit(client, requests.data(), requests.size(), &batch) == KARU_OK,
          "submit reads whose lookup fails");
    int failed = 0;
    karu_done done{};
    while (batch != nullptr && karu_batch_next(batch, &done, -1) == KARU_OK) {
        const auto index = static_cast<const karu_req*>(done.tag) - requests.data();
        const std::string expected =
            "/vsis3/bucket/object-" + std::to_string(index) + ": AWS credential_process exited";
        failed += done.status == KARU_ERR_CREDENTIALS &&
                  std::string_view(karu_last_error()).starts_with(expected);
    }
    check(failed == 4, "a shared failure names the object of each read");
    karu_batch_free(batch);
}

// Path options give two buckets of one client their own keys.
void keys_of_each_bucket(const std::string& base) {
    karu_config* config = nullptr;
    check(karu_config_create_empty(&config) == KARU_OK, "create a config for two buckets");
    check(karu_config_set_option(config, "AWS_S3_ENDPOINT", base.c_str()) == KARU_OK &&
              karu_config_set_option(config, "AWS_VIRTUAL_HOSTING", "NO") == KARU_OK &&
              karu_config_set_option(config, "AWS_REGION", "us-east-1") == KARU_OK,
          "set the options of both buckets");
    for (const std::string bucket : {"left", "right"}) {
        const std::string prefix = "/vsis3/" + bucket;
        check(karu_config_set_path_option(config, prefix.c_str(), "AWS_ACCESS_KEY_ID",
                                          (bucket + "-key").c_str()) == KARU_OK &&
                  karu_config_set_path_option(config, prefix.c_str(), "AWS_SECRET_ACCESS_KEY",
                                              "secret") == KARU_OK,
              "set the keys of a bucket");
    }
    karu_client* client = nullptr;
    check(karu_client_create(config, &client) == KARU_OK, "create a client with path options");
    karu_config_free(config);
    // The second round finds the keys in the cache.
    for (int round = 0; round < 2; ++round) {
        std::array<unsigned char, 4> bytes{};
        check(fetch(client, "s3://left/odd/owner", 0, bytes) == KARU_OK &&
                  fetch(client, "s3://right/odd/owner", 0, bytes) == KARU_OK,
              "each bucket is read with its own keys");
    }
    karu_client_free(client);
}

void token_stays_at_its_origin(const std::string& base) {
    const TestClient client({{"HF_ENDPOINT", base}, {"HF_TOKEN", "hub-token"}});
    std::array<unsigned char, 4> bytes{};
    check(fetch(client, "hf://datasets/org/repo/odd/to-a-cdn", 0, bytes) == KARU_OK,
          "a Hugging Face read follows a redirect to a CDN");
    std::array<unsigned char, 1> leaked{1};
    check(fetch(TestClient(), base + "/redirect-leak-status", 0, leaked) == KARU_OK &&
              leaked[0] == 0,
          "the Hugging Face token stays at its origin");
}

} // namespace

void test_http_credentials(const std::string& base) {
    keys_of_each_bucket(base);
    token_stays_at_its_origin(base);
    shared_lookup(base);
    lookup_counts_towards_the_timeout(base);
    shared_failure(base);
}

} // namespace karu::test
