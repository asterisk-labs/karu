// Fails one allocation at a time in batch submission and completion, and checks
// that every failure reaches the caller as a status and leaves the client usable.

#include "karu/karu.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <new>
#include <random>
#include <string>
#include <system_error>
#include <vector>

namespace {

// Allocations left before one fails on this thread, or -1 when off.
constinit thread_local long caller_budget = -1;
constinit thread_local bool is_caller = false;
std::atomic<bool> workers_armed{false};
std::atomic<long> worker_budget{0};
std::atomic<bool> fired{false};

bool inject() noexcept {
    if (caller_budget >= 0 && caller_budget-- == 0) {
        fired.store(true);
        return true;
    }
    if (!is_caller && workers_armed.load(std::memory_order_relaxed) &&
        worker_budget.fetch_sub(1) == 0) {
        fired.store(true);
        return true;
    }
    return false;
}

void* allocate(std::size_t size) noexcept {
    return inject() ? nullptr : std::malloc(size == 0 ? 1 : size);
}

void* allocate_or_throw(std::size_t size) {
    if (void* memory = allocate(size))
        return memory;
    throw std::bad_alloc();
}

} // namespace

// Every replaceable form but the aligned ones, so sanitizers see matching pairs.
void* operator new(std::size_t size) {
    return allocate_or_throw(size);
}
void* operator new[](std::size_t size) {
    return allocate_or_throw(size);
}
void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
    return allocate(size);
}
void* operator new[](std::size_t size, const std::nothrow_t&) noexcept {
    return allocate(size);
}
void operator delete(void* memory) noexcept {
    std::free(memory);
}
void operator delete[](void* memory) noexcept {
    std::free(memory);
}
void operator delete(void* memory, std::size_t) noexcept {
    std::free(memory);
}
void operator delete[](void* memory, std::size_t) noexcept {
    std::free(memory);
}
void operator delete(void* memory, const std::nothrow_t&) noexcept {
    std::free(memory);
}
void operator delete[](void* memory, const std::nothrow_t&) noexcept {
    std::free(memory);
}

namespace {

int failures = 0;

void check(bool condition, const char* message, long point) {
    if (condition)
        return;
    ++failures;
    std::fprintf(stderr, "FAIL at allocation %ld: %s (%s)\n", point, message, karu_last_error());
}

constexpr std::uint64_t kFileSize = 4096;

unsigned char expected_byte(std::uint64_t offset) {
    return static_cast<unsigned char>((offset * 31 + 7) & 0xff);
}

struct Range {
    std::uint64_t offset;
    std::uint64_t length;
    bool owned; // Karu allocates the destination
    karu_status status;
    std::uint64_t got;
};

// Three transfers with a 64 byte gap: two coalesced ranges, one Karu-owned
// buffer, and a coalesced pair whose second range crosses the end of file.
constexpr std::array<Range, 5> kRanges{{
    {0, 100, false, KARU_OK, 100},
    {120, 50, false, KARU_OK, 50},
    {2000, 64, true, KARU_OK, 64},
    {kFileSize - 20, 10, false, KARU_OK, 10},
    {kFileSize - 10, 20, false, KARU_ERR_RANGE, 10},
}};

bool same_bytes(const void* buffer, std::uint64_t offset, std::uint64_t length) {
    const auto* bytes = static_cast<const unsigned char*>(buffer);
    for (std::uint64_t index = 0; index < length; ++index) {
        if (bytes[index] != expected_byte(offset + index))
            return false;
    }
    return true;
}

// Submits kRanges, drains them and frees the batch. When nomem_allowed, a
// submit or a completion may fail with KARU_ERR_NOMEM instead.
void run(karu_client* client, const karu_locator* locator, bool nomem_allowed, long point) {
    std::array<std::array<unsigned char, 128>, kRanges.size()> buffers{};
    std::array<int, kRanges.size()> tags{};
    std::array<karu_req, kRanges.size()> requests{};
    for (std::size_t index = 0; index < kRanges.size(); ++index) {
        const Range& range = kRanges[index];
        requests[index] = {locator,      range.offset,
                           range.length, range.owned ? nullptr : buffers[index].data(),
                           &tags[index], nullptr};
    }
    karu_submit_options options = KARU_SUBMIT_OPTIONS_INIT;
    options.coalesce_gap = 64;
    karu_batch* batch = nullptr;
    const karu_status submitted =
        karu_client_submit_with(client, requests.data(), requests.size(), &options, &batch);
    if (submitted != KARU_OK) {
        check(nomem_allowed && submitted == KARU_ERR_NOMEM, "submit status", point);
        check(batch == nullptr, "failed submit left a batch", point);
        return;
    }

    std::array<int, kRanges.size()> seen{};
    for (;;) {
        karu_done done{};
        const karu_status step = karu_batch_next(batch, &done, 10000);
        if (step == KARU_END)
            break;
        if (step != KARU_OK) {
            check(false, "karu_batch_next did not complete", point);
            break;
        }
        const auto index = static_cast<std::size_t>(static_cast<int*>(done.tag) - tags.data());
        if (index >= kRanges.size()) {
            check(false, "unknown tag", point);
            continue;
        }
        const Range& range = kRanges[index];
        ++seen[index];
        check(range.owned || done.buffer == buffers[index].data(), "buffer", point);
        if (done.status == KARU_ERR_NOMEM && nomem_allowed) {
            check(done.got == 0, "failed completion reports bytes", point);
        } else {
            check(done.status == range.status, "completion status", point);
            check(done.got == range.got, "completion length", point);
            check(done.buffer != nullptr && same_bytes(done.buffer, range.offset, done.got),
                  "completion bytes", point);
        }
        if (range.owned)
            karu_free(done.buffer);
    }
    for (const int count : seen)
        check(count == 1, "each request completes once", point);
    karu_batch_free(batch);
}

karu_status unused_provider(void*, karu_credentials_kind, const char*, karu_credentials*) {
    return KARU_ERR_CREDENTIALS;
}

void count_release(void* user_data) {
    ++*static_cast<int*>(user_data);
}

// user_data changes hands only when the provider is installed.
long provider_ownership() {
    for (long point = 0;; ++point) {
        karu_config* config = nullptr;
        if (karu_config_create_empty(&config) != KARU_OK) {
            check(false, "config create", point);
            return point;
        }
        int released = 0;
        caller_budget = point;
        const karu_status status = karu_config_set_credentials_provider(
            config, KARU_CREDENTIALS_AWS, unused_provider, &released, count_release);
        caller_budget = -1;
        check(status == KARU_OK || status == KARU_ERR_NOMEM, "set provider status", point);
        check(released == 0, "release before the config is freed", point);
        karu_config_free(config);
        check(released == (status == KARU_OK ? 1 : 0), "release runs once, if at all", point);
        if (status == KARU_OK || failures > 0)
            return point;
    }
}

// A hermetic client whose engine starts on its first submit.
karu_client* make_client() {
    karu_config* config = nullptr;
    karu_client* client = nullptr;
    if (karu_config_create_empty(&config) != KARU_OK ||
        karu_client_create(config, &client) != KARU_OK)
        check(false, "client create", -1);
    karu_config_free(config);
    return client;
}

// Fails the nth allocation of a read, for every n, first on the submitting thread
// and then on the workers.
void read_with_failures(const std::string& uri) {
    karu_locator* locator = nullptr;
    if (karu_resolve(uri.c_str(), &locator) != KARU_OK) {
        check(false, "resolve", -1);
        return;
    }

    // Includes the lazy engine start, the plan, the batch nodes and the drain.
    long caller_points = 0;
    for (;; ++caller_points) {
        karu_client* client = make_client();
        if (client == nullptr)
            break;
        fired.store(false);
        caller_budget = caller_points;
        run(client, locator, true, caller_points);
        caller_budget = -1;
        run(client, locator, false, caller_points);
        karu_client_free(client);
        if (!fired.load() || failures > 0 || caller_points > 10000)
            break;
    }

    // Includes delivery.
    long worker_points = 0;
    karu_client* client = make_client();
    if (client != nullptr) {
        run(client, locator, false, -1);
        for (;; ++worker_points) {
            fired.store(false);
            worker_budget.store(worker_points);
            workers_armed.store(true);
            run(client, locator, true, worker_points);
            workers_armed.store(false);
            run(client, locator, false, worker_points);
            if (!fired.load() || failures > 0 || worker_points > 10000)
                break;
        }
    }
    karu_client_free(client);
    karu_locator_free(locator);
    std::printf("%s: %ld caller and %ld worker allocation failures\n", uri.c_str(), caller_points,
                worker_points);
    check(caller_points > 0 && worker_points > 0, "both loops inject a failure", -1);
}

} // namespace

// tests/http_server.py runs this and passes its port.
int main(int argc, char** argv) {
    is_caller = true;
    if (argc != 2)
        return 2;
    const std::filesystem::path path =
        std::filesystem::temp_directory_path() /
        ("karu-oom-" + std::to_string(std::random_device{}()) + ".bin");
    {
        std::vector<char> bytes(kFileSize);
        for (std::uint64_t index = 0; index < kFileSize; ++index)
            bytes[index] = static_cast<char>(expected_byte(index));
        std::ofstream(path, std::ios::binary).write(bytes.data(), kFileSize);
    }
    check(provider_ownership() > 0, "no failure injected while setting a provider", -1);
    // Karu reads local paths as UTF-8; path.string() is the ANSI code page on Windows.
    const std::u8string utf8 = path.u8string();
    read_with_failures(std::string(utf8.begin(), utf8.end()));
    read_with_failures("http://127.0.0.1:" + std::string(argv[1]) + "/object");
    std::error_code ignored;
    std::filesystem::remove(path, ignored);
    if (failures > 0) {
        std::fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    return 0;
}
