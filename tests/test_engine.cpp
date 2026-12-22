#include "error.hpp"
#include "karu/karu.h"
#include "karu/karu.hpp"
#include "locator.hpp"
#include "platform.hpp"
#include "runtime/batch.hpp"
#include "runtime/engine.hpp"
#include "runtime/http_response.hpp"
#include "runtime/planner.hpp"
#include "runtime/transport.hpp"
#include "test_support.hpp"

#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <span>
#include <string>
#include <thread>
#include <vector>

#ifndef _WIN32
#include <csignal>
#include <sys/wait.h>
#include <unistd.h>
#endif

#if defined(__SANITIZE_THREAD__)
#define KARU_TEST_THREAD_SANITIZER 1
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define KARU_TEST_THREAD_SANITIZER 1
#endif
#endif

namespace karu::test {

void test_local_engine() {
    SECTION("local engine");
    const auto data = make_fixture(1u << 20);
    karu_config* config = nullptr;
    karu_client* client = nullptr;
    karu_locator* object = nullptr;
    EQ(karu_config_create_empty(&config), KARU_OK);
    EQ(karu_config_set_option(config, "KARU_COALESCE_GAP", "4096"), KARU_OK);
    EQ(karu_client_create(config, &client), KARU_OK);
    EQ(karu_resolve(fixture_path.c_str(), &object), KARU_OK);

    std::uint64_t size = 0;
    EQ(karu_client_size(client, object, &size), KARU_OK);
    EQ(size, data.size());

    constexpr std::size_t count = 128;
    constexpr std::size_t length = 511;
    std::vector<std::array<unsigned char, length>> buffers(count);
    std::vector<karu_req> requests(count);
    for (std::size_t index = 0; index < count; ++index) {
        requests[index] = karu_req{
            object, index * 4096, length, buffers[index].data(), reinterpret_cast<void*>(index + 1),
            nullptr};
    }
    karu_batch* batch = nullptr;
    EQ(karu_client_submit(client, requests.data(), requests.size(), &batch), KARU_OK);
    std::size_t completed = 0;
    for (;;) {
        karu_done done{};
        const karu_status status = karu_batch_next(batch, &done, -1);
        if (status == KARU_END)
            break;
        EQ(status, KARU_OK);
        EQ(done.status, KARU_OK);
        EQ(done.got, length);
        const std::size_t index = reinterpret_cast<std::size_t>(done.tag) - 1;
        OK(std::memcmp(buffers[index].data(), data.data() + index * 4096, length) == 0);
        ++completed;
    }
    EQ(completed, count);
    karu_batch_free(batch);
    karu_locator_free(object);
    karu_client_free(client);
    karu_config_free(config);
}

void test_windows_allocations_and_errors() {
    SECTION("windows, allocation and errors");
    const auto data = make_fixture(8192);
    karu_config* config = nullptr;
    karu_client* client = nullptr;
    karu_locator* window = nullptr;
    EQ(karu_config_create_empty(&config), KARU_OK);
    EQ(karu_client_create(config, &client), KARU_OK);
    const std::string window_uri = "/vsisubfile/1000_2000," + fixture_path;
    EQ(karu_resolve(window_uri.c_str(), &window), KARU_OK);

    std::uint64_t size = 0;
    EQ(karu_client_size(client, window, &size), KARU_OK);
    EQ(size, 2000u);

    std::array<unsigned char, 100> destination{};
    karu_req good{window, 50, destination.size(), destination.data(), nullptr, nullptr};
    EQ(karu_client_fetch(client, &good, 1), KARU_OK);
    OK(std::memcmp(destination.data(), data.data() + 1050, destination.size()) == 0);

    karu_req outside{window, 1950, destination.size(), destination.data(), nullptr, nullptr};
    EQ(karu_client_fetch(client, &outside, 1), KARU_ERR_RANGE);

    karu_req unbounded{window, 0, KARU_TO_END, destination.data(), nullptr, nullptr};
    EQ(karu_client_fetch(client, &unbounded, 1), KARU_ERR_INVALID);

    karu_req allocated{window, 128, 256, nullptr, reinterpret_cast<void*>(42), nullptr};
    karu_batch* batch = nullptr;
    EQ(karu_client_submit(client, &allocated, 1, &batch), KARU_OK);
    karu_done done{};
    EQ(karu_batch_next(batch, &done, -1), KARU_OK);
    EQ(done.status, KARU_OK);
    EQ(done.got, 256u);
    OK(done.buffer != nullptr);
    if (done.buffer != nullptr)
        OK(std::memcmp(done.buffer, data.data() + 1128, 256) == 0);
    karu_free(done.buffer);
    EQ(karu_batch_next(batch, &done, -1), KARU_END);
    karu_batch_free(batch);
    EQ(karu_client_fetch(client, &allocated, 1), KARU_ERR_INVALID);

    // Both ends of a local file, of a window, and of an object shorter than them.
    karu_locator* whole = nullptr;
    EQ(karu_resolve(fixture_path.c_str(), &whole), KARU_OK);
    std::array<unsigned char, 100> head{};
    std::array<unsigned char, 100> tail{};
    karu_object_info info = KARU_OBJECT_INFO_INIT;
    EQ(karu_client_read_ends(client, whole, head.data(), head.size(), tail.data(), tail.size(),
                             &info),
       KARU_OK);
    EQ(info.size, data.size());
    EQS(info.etag, "");
    OK(std::memcmp(head.data(), data.data(), head.size()) == 0);
    OK(std::memcmp(tail.data(), data.data() + data.size() - tail.size(), tail.size()) == 0);
    EQ(karu_client_read_ends(client, window, head.data(), head.size(), tail.data(), tail.size(),
                             &info),
       KARU_OK);
    EQ(info.size, 2000u);
    OK(std::memcmp(head.data(), data.data() + 1000, head.size()) == 0);
    OK(std::memcmp(tail.data(), data.data() + 2900, tail.size()) == 0);
    std::vector<unsigned char> long_head(10000);
    std::vector<unsigned char> long_tail(10000);
    EQ(karu_client_read_ends(client, whole, long_head.data(), long_head.size(), long_tail.data(),
                             long_tail.size(), &info),
       KARU_OK);
    EQ(info.size, data.size());
    OK(std::memcmp(long_head.data(), data.data(), data.size()) == 0);
    OK(std::memcmp(long_tail.data(), data.data(), data.size()) == 0);
    EQ(karu_client_read_ends(client, whole, nullptr, 0, nullptr, 0, &info), KARU_OK);
    EQ(info.size, data.size());
    karu_locator* past = nullptr;
    const std::string past_uri = "/vsisubfile/8000_500," + fixture_path;
    EQ(karu_resolve(past_uri.c_str(), &past), KARU_OK);
    EQ(karu_client_read_ends(client, past, head.data(), head.size(), tail.data(), tail.size(),
                             &info),
       KARU_ERR_RANGE);
    karu_locator_free(past);
    karu_locator_free(whole);

    karu_locator* missing = nullptr;
    const std::string missing_path = fixture_path + ".missing";
    std::filesystem::remove(missing_path);
    EQ(karu_resolve(missing_path.c_str(), &missing), KARU_OK);
    EQ(karu_client_size(client, missing, &size), KARU_ERR_IO);
    karu_req missing_read{missing, 0, destination.size(), destination.data(), nullptr, nullptr};
    EQ(karu_client_fetch(client, &missing_read, 1), KARU_ERR_IO);
    EQ(karu_client_read_ends(client, missing, head.data(), head.size(), tail.data(), tail.size(),
                             &info),
       KARU_ERR_IO);

    karu_locator* malformed = nullptr;
    EQ(karu_resolve("", &malformed), KARU_ERR_URI);
    EQ(karu_resolve("/vsizip/archive.zip/file", &malformed), KARU_ERR_UNSUPPORTED);
    EQ(karu_resolve(nullptr, &malformed), KARU_ERR_INVALID);
    OK(std::strlen(karu_last_error()) > 0);

    // Out-of-memory handlers report through the two-part form, which truncates the
    // same way.
    karu::set_error("karu_client_submit", "out of memory");
    EQS(karu_last_error(), "karu_client_submit: out of memory");
    karu::set_error(std::string(600, 'x'), "lost");
    EQS(karu_last_error(), std::string(511, 'x'));
    // A two-byte character that does not fit is dropped whole.
    karu::set_error(std::string(510, 'x') + "\xC3\xA9");
    EQS(karu_last_error(), std::string(510, 'x'));
    karu_clear_error();

    karu_locator_free(missing);
    karu_locator_free(window);
    karu_client_free(client);
    karu_config_free(config);
}

void test_batch_lifetimes_and_concurrency() {
    SECTION("batch lifetime and concurrency");
    const auto data = make_fixture(4u << 20);
    karu_config* config = nullptr;
    karu_client* client = nullptr;
    karu_locator* object = nullptr;
    EQ(karu_config_create_empty(&config), KARU_OK);
    EQ(karu_config_set_option(config, "KARU_COALESCE_GAP", "0"), KARU_OK);
    EQ(karu_client_create(config, &client), KARU_OK);
    EQ(karu_resolve(fixture_path.c_str(), &object), KARU_OK);

    constexpr std::size_t count = 256;
    std::vector<std::array<unsigned char, 4096>> buffers(count);
    std::vector<karu_req> requests(count);
    for (std::size_t index = 0; index < count; ++index) {
        requests[index] = karu_req{object,
                                   index * 8192,
                                   buffers[index].size(),
                                   buffers[index].data(),
                                   reinterpret_cast<void*>(index + 1),
                                   nullptr};
    }
    karu_batch* batch = nullptr;
    EQ(karu_client_submit(client, requests.data(), requests.size(), &batch), KARU_OK);

    // A batch owns the engine and copies locator identity; all three setup
    // objects can go away while the submitted buffers remain valid.
    karu_locator_free(object);
    object = nullptr;
    karu_client_free(client);
    client = nullptr;
    karu_config_free(config);
    config = nullptr;
    karu_done first{};
    const karu_status polled = karu_batch_next(batch, &first, 0);
    OK(polled == KARU_OK || polled == KARU_TIMEOUT);
    karu_batch_free(batch);

    // Fresh shared client: concurrent positional reads do not share a cursor.
    EQ(karu_config_create_empty(&config), KARU_OK);
    EQ(karu_client_create(config, &client), KARU_OK);
    EQ(karu_resolve(fixture_path.c_str(), &object), KARU_OK);
    std::atomic<int> errors{0};

    // Repeatedly abandon batches from several submitter threads. This keeps
    // cancellation, Karu-owned buffers, and a shared engine under contention.
    std::vector<std::thread> cancellers;
    for (std::size_t thread_index = 0; thread_index < 4; ++thread_index) {
        cancellers.emplace_back([&, thread_index] {
            for (std::size_t iteration = 0; iteration < 20; ++iteration) {
                std::array<karu_req, 24> cancelled{};
                for (std::size_t index = 0; index < cancelled.size(); ++index) {
                    const std::size_t offset =
                        (thread_index * 65537 + iteration * 4099 + index * 8191) %
                        (data.size() - 257);
                    cancelled[index] = karu_req{object, offset, 257, nullptr, nullptr, nullptr};
                }
                karu_batch* abandoned = nullptr;
                if (karu_client_submit(client, cancelled.data(), cancelled.size(), &abandoned) !=
                    KARU_OK) {
                    ++errors;
                    continue;
                }
                karu_batch_free(abandoned);
            }
        });
    }
    for (std::thread& canceller : cancellers)
        canceller.join();
    EQ(errors.load(), 0);

    std::vector<std::thread> readers;
    for (std::size_t thread_index = 0; thread_index < 8; ++thread_index) {
        readers.emplace_back([&, thread_index] {
            std::array<unsigned char, 257> output{};
            for (std::size_t iteration = 0; iteration < 16; ++iteration) {
                const std::size_t offset =
                    (thread_index * 65537 + iteration * 4099) % (data.size() - output.size());
                karu_req request{object, offset, output.size(), output.data(), nullptr, nullptr};
                if (karu_client_fetch(client, &request, 1) != KARU_OK ||
                    std::memcmp(output.data(), data.data() + offset, output.size()) != 0) {
                    ++errors;
                }
            }
        });
    }
    for (std::thread& reader : readers)
        reader.join();
    EQ(errors.load(), 0);

    // A batch is a concurrent completion queue: multiple consumers must
    // collectively observe every completion exactly once and may all reach END.
    constexpr std::size_t shared_count = 256;
    std::vector<std::array<unsigned char, 257>> shared_buffers(shared_count);
    std::vector<karu_req> shared_requests(shared_count);
    for (std::size_t index = 0; index < shared_count; ++index) {
        const std::size_t offset = index * 4099;
        shared_requests[index] =
            karu_req{object,  offset, shared_buffers[index].size(), shared_buffers[index].data(),
                     nullptr, nullptr};
    }
    karu_batch* shared_batch = nullptr;
    EQ(karu_client_submit(client, shared_requests.data(), shared_requests.size(), &shared_batch),
       KARU_OK);
    std::atomic<std::size_t> shared_ready{0};
    std::atomic<int> shared_ends{0};
    std::array<std::thread, 8> consumers;
    for (std::thread& consumer : consumers) {
        consumer = std::thread([&] {
            for (;;) {
                karu_done done{};
                const karu_status status = karu_batch_next(shared_batch, &done, -1);
                if (status == KARU_END) {
                    ++shared_ends;
                    return;
                }
                if (status != KARU_OK || done.status != KARU_OK) {
                    ++errors;
                    return;
                }
                ++shared_ready;
            }
        });
    }
    for (std::thread& consumer : consumers)
        consumer.join();
    EQ(errors.load(), 0);
    EQ(shared_ready.load(), shared_count);
    EQ(shared_ends.load(), static_cast<int>(consumers.size()));
    for (std::size_t index = 0; index < shared_count; ++index)
        OK(std::memcmp(shared_buffers[index].data(), data.data() + index * 4099,
                       shared_buffers[index].size()) == 0);
    karu_batch_free(shared_batch);

    // Undrained Karu-owned buffers remain owned by the batch.
    std::array<karu_req, 32> owned{};
    for (std::size_t index = 0; index < owned.size(); ++index)
        owned[index] = karu_req{object, index * 1024, 512, nullptr, nullptr, nullptr};
    batch = nullptr;
    EQ(karu_client_submit(client, owned.data(), owned.size(), &batch), KARU_OK);
    karu_batch_free(batch);

    karu_locator_free(object);
    karu_client_free(client);
    karu_config_free(config);
}

#ifndef _WIN32
namespace {

struct BlockingCredentials {
    std::atomic<bool> entered{false};
    std::atomic<bool> release{false};
};

karu_status blocking_credentials(void* user_data, karu_credentials_kind, const char*,
                                 karu_credentials*) {
    auto& state = *static_cast<BlockingCredentials*>(user_data);
    state.entered.store(true, std::memory_order_release);
    while (!state.release.load(std::memory_order_acquire))
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    return KARU_ERR_CREDENTIALS;
}

} // namespace
#endif

void test_batch_across_fork() {
#ifndef _WIN32
    SECTION("batches across fork");
    const auto data = make_fixture(64u << 10);
    BlockingCredentials credentials;
    karu_config* config = nullptr;
    karu_client* client = nullptr;
    karu_locator* remote = nullptr;
    karu_locator* local = nullptr;
    EQ(karu_config_create_empty(&config), KARU_OK);
    EQ(karu_config_set_credentials_provider(config, KARU_CREDENTIALS_AWS, blocking_credentials,
                                            &credentials, nullptr),
       KARU_OK);
    EQ(karu_client_create(config, &client), KARU_OK);
    karu_config_free(config);
    EQ(karu_resolve("s3://bucket/fork", &remote), KARU_OK);
    EQ(karu_resolve(fixture_path.c_str(), &local), KARU_OK);

    // Hold the transfer in a credential worker until after fork().
    std::array<unsigned char, 16> remote_buffer{};
    const karu_req pending{remote, 0, remote_buffer.size(), remote_buffer.data(), nullptr, nullptr};
    karu_batch* batch = nullptr;
    EQ(karu_client_submit(client, &pending, 1, &batch), KARU_OK);
    const auto started = std::chrono::steady_clock::now();
    while (!credentials.entered.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now() - started < std::chrono::seconds(5)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    OK(credentials.entered.load(std::memory_order_acquire));

    const pid_t child = ::fork();
    if (child == 0) {
        // Neither call may wait for the parent's credential worker.
        ::alarm(10);
        int code = 0;
        karu_done done{};
        if (karu_batch_next(batch, &done, -1) != KARU_ERR_INVALID)
            code |= 1;
        if (std::strstr(karu_last_error(), "fork") == nullptr)
            code |= 2;
        karu_batch_free(batch);
#ifndef KARU_TEST_THREAD_SANITIZER
        // TSan cannot create threads after fork; other builds recreate the engine
        // from two threads at once. This is a smoke test: a lost race in
        // acquire_engine() is not reliably visible from here.
        std::atomic<int> failed{0};
        const auto fetch = [&] {
            std::array<unsigned char, 64> buffer{};
            karu_req request{local, 1000, buffer.size(), buffer.data(), nullptr, nullptr};
            if (karu_client_fetch(client, &request, 1) != KARU_OK ||
                std::memcmp(buffer.data(), data.data() + 1000, buffer.size()) != 0) {
                failed.fetch_add(1);
            }
        };
        std::thread other(fetch);
        fetch();
        other.join();
        if (failed.load() != 0)
            code |= 4;
#endif
        ::_exit(code);
    }
    OK(child > 0);
    int status = 0;
    pid_t waited = 0;
    if (child > 0) {
        const auto forked = std::chrono::steady_clock::now();
        while ((waited = ::waitpid(child, &status, WNOHANG)) == 0 &&
               std::chrono::steady_clock::now() - forked < std::chrono::seconds(20)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        if (waited == 0) {
            ::kill(child, SIGKILL);
            waited = ::waitpid(child, &status, 0);
        }
    }
    EQ(waited, child);
    OK(WIFEXITED(status));
    EQ(WIFEXITED(status) ? WEXITSTATUS(status) : -1, 0);

    // The parent still owns the batch and drains it normally.
    credentials.release.store(true, std::memory_order_release);
    karu_done done{};
    EQ(karu_batch_next(batch, &done, -1), KARU_OK);
    EQ(done.status, KARU_ERR_CREDENTIALS);
    EQ(karu_batch_next(batch, &done, -1), KARU_END);
    karu_batch_free(batch);
    karu_locator_free(local);
    karu_locator_free(remote);
    karu_client_free(client);
#endif
}

void test_engine_shutdown() {
    SECTION("engine shutdown");
    const karu::ConfigSnapshot config = must_freeze(karu::ConfigBuilder(false));
    for (int iteration = 0; iteration < 64; ++iteration) {
        karu::Engine engine(config);
    }
    // Stopping an idle engine must neither hang nor race; the sanitizers judge it.
}

void test_planner_scope() {
    SECTION("batch-only coalescing");
    karu::Locator object{must_resolve("https://example.test/a")};
    std::array<std::byte, 32> first{};
    std::array<std::byte, 32> second{};
    const karu::Request requests[] = {
        {&object, 0, first.size(), first.data(), nullptr, {}},
        {&object, first.size(), second.size(), second.data(), nullptr, {}},
    };
    karu::BatchCore no_merge;
    karu_status status = KARU_OK;
    karu::ClientOptions options;
    options.coalesce_gap = 0;
    auto separate = karu::plan_transfers(no_merge, requests, options, status);
    EQ(status, KARU_OK);
    EQ(separate.transfers.size(), 2u);
    OK(separate.transfers[0]->locator == separate.transfers[1]->locator);
    karu::BatchCore merge;
    options.coalesce_gap = 1;
    auto together = karu::plan_transfers(merge, requests, options, status);
    EQ(status, KARU_OK);
    EQ(together.transfers.size(), 1u);

    const karu::Request conditioned[] = {
        {&object, 0, first.size(), first.data(), nullptr, "\"one\""},
        {&object, first.size(), second.size(), second.data(), nullptr, "\"two\""},
    };
    karu::BatchCore identities;
    auto isolated = karu::plan_transfers(identities, conditioned, options, status);
    EQ(status, KARU_OK);
    EQ(isolated.transfers.size(), 2u);

    const karu::Request sparse[] = {
        {&object, 0, 1, first.data(), nullptr, {}},
        {&object, 100, 1, second.data(), nullptr, {}},
    };
    options.coalesce_gap = 100;
    options.coalesce_limit = 64;
    karu::BatchCore span_limited;
    auto spans = karu::plan_transfers(span_limited, sparse, options, status);
    EQ(spans.transfers.size(), 2u);

    options.coalesce_limit = 1024;
    options.coalesce_amplification = 16;
    karu::BatchCore amplification_limited;
    auto amplified = karu::plan_transfers(amplification_limited, sparse, options, status);
    EQ(amplified.transfers.size(), 2u);

    options.coalesce_amplification = 1024;
    options.coalesce_parts = 1;
    karu::BatchCore part_limited;
    auto parts = karu::plan_transfers(part_limited, sparse, options, status);
    EQ(parts.transfers.size(), 2u);

    // Duplicate logical reads share one transfer and retain distinct parts.
    const karu::Request duplicates[] = {
        {&object, 300, first.size(), first.data(), reinterpret_cast<void*>(1), {}},
        {&object, 300, second.size(), second.data(), reinterpret_cast<void*>(2), {}},
    };
    options = {};
    karu::BatchCore duplicate_batch;
    auto duplicate_plan = karu::plan_transfers(duplicate_batch, duplicates, options, status);
    EQ(status, KARU_OK);
    EQ(duplicate_plan.transfers.size(), 1u);
    EQ(duplicate_plan.transfers.front()->length, first.size());
    EQ(duplicate_plan.transfers.front()->parts.size(), 2u);
    EQ(duplicate_plan.transfers.front()->parts[0].relative_offset, 0u);
    EQ(duplicate_plan.transfers.front()->parts[1].relative_offset, 0u);

    // Keep the amplification guard honest for a sparse batch. This is the
    // synthetic pattern used by benchmarks/coalescing.cpp.
    constexpr std::size_t request_count = 1'000;
    constexpr std::uint64_t request_length = 64u << 10;
    constexpr std::uint64_t request_stride = 1u << 20;
    std::vector<karu::Request> strided(request_count);
    for (std::size_t index = 0; index < strided.size(); ++index) {
        strided[index] = {&object, index * request_stride, request_length, first.data(), nullptr,
                          {}};
    }
    karu::BatchCore strided_batch;
    auto strided_plan = karu::plan_transfers(strided_batch, strided, {}, status);
    EQ(status, KARU_OK);
    EQ(strided_plan.transfers.size(), 16u);
    std::uint64_t fetched = 0;
    for (const auto& transfer : strided_plan.transfers)
        fetched += transfer->length;
    const std::uint64_t requested = request_count * request_length;
    OK(fetched <= requested * karu::ClientOptions{}.coalesce_amplification);

    // Local batches may share one read only when their ranges touch. Reading
    // a local gap provides no network round-trip to amortize.
    karu::Locator file{must_resolve(fixture_path)};
    const karu::Request local_sparse[] = {
        {&file, 0, first.size(), first.data(), nullptr, {}},
        {&file, 64, second.size(), second.data(), nullptr, {}},
    };
    options = {};
    karu::BatchCore local_sparse_batch;
    auto local_separate = karu::plan_transfers(local_sparse_batch, local_sparse, options, status);
    EQ(status, KARU_OK);
    EQ(local_separate.transfers.size(), 2u);

    const karu::Request local_contiguous[] = {
        {&file, 0, first.size(), first.data(), nullptr, {}},
        {&file, first.size(), second.size(), second.data(), nullptr, {}},
    };
    karu::BatchCore local_contiguous_batch;
    auto local_together =
        karu::plan_transfers(local_contiguous_batch, local_contiguous, options, status);
    EQ(status, KARU_OK);
    EQ(local_together.transfers.size(), 1u);

    // Exercise each arithmetic rejection independently. The planner must
    // report these as immediate range completions without wrapping offsets.
    std::byte invalid_destination{};
    karu::Locator outside_window{must_resolve("https://example.test/window")};
    outside_window.resolved.window_length = 8;
    karu::Locator absolute_overflow{must_resolve("https://example.test/absolute?token=secret")};
    absolute_overflow.resolved.window_offset = std::numeric_limits<std::uint64_t>::max() - 3;
    karu::Locator end_overflow{must_resolve("https://example.test/end")};
    const std::array<karu::Request, 3> invalid_ranges{{
        {&outside_window, 9, 1, &invalid_destination, reinterpret_cast<void*>(1), {}},
        {&absolute_overflow, 4, 1, &invalid_destination, reinterpret_cast<void*>(2), {}},
        {&end_overflow,
         std::numeric_limits<std::uint64_t>::max() - 3,
         8,
         &invalid_destination,
         reinterpret_cast<void*>(3),
         {}},
    }};
    karu::BatchCore invalid_batch;
    auto invalid_plan = karu::plan_transfers(invalid_batch, invalid_ranges, {}, status);
    EQ(status, KARU_OK);
    OK(invalid_plan.transfers.empty());
    EQ(invalid_plan.immediate.size(), invalid_ranges.size());
    for (const auto& completion : invalid_plan.immediate)
        EQ(completion.status, KARU_ERR_RANGE);
    OK(invalid_plan.immediate[0].detail.find("leaves the locator window") != std::string::npos);
    OK(invalid_plan.immediate[1].detail.find("overflows its absolute offset") != std::string::npos);
    OK(invalid_plan.immediate[1].detail.find("secret") == std::string::npos);
    OK(invalid_plan.immediate[1].detail.find("<redacted>") != std::string::npos);
    OK(invalid_plan.immediate[2].detail.find("overflows its end offset") != std::string::npos);
}

void test_transport_statuses() {
    SECTION("transport status classification");
    karu::Transfer transfer;
    transfer.exchange = std::make_unique<karu::HttpExchange>();
    transfer.exchange->buffers = std::make_unique<karu::HttpBuffers>();
    transfer.exchange->http = std::make_unique<karu::HttpRequestOptions>();
    transfer.exchange->request_url = "https://example.test/object";
    transfer.exchange->head.status = 302;
    OK(!karu::transport::succeeded(transfer, CURLE_OK));
    EQ(karu::transport::failure(transfer, CURLE_OK).status, KARU_ERR_HTTP);
    transfer.exchange->head.status = 404;
    EQ(karu::transport::failure(transfer, CURLE_OK).status, KARU_ERR_NOT_FOUND);
    transfer.exchange->head.status = 412;
    EQ(karu::transport::failure(transfer, CURLE_OK).status, KARU_ERR_PRECONDITION);
    transfer.exchange->request_url = "https://example.test/object?token=secret";
    transfer.exchange->head.status = 404;
    const auto redacted = karu::transport::failure(transfer, CURLE_OK);
    OK(redacted.detail.find("secret") == std::string::npos);
    OK(redacted.detail.find("<redacted>") != std::string::npos);

    auto transfer_locator = std::make_shared<karu::Locator>();
    transfer_locator->resolved.backend = karu::Backend::S3;
    transfer.locator = std::move(transfer_locator);
    transfer.exchange->head.status = 403;
    constexpr std::string_view expired = "<Error><Code>ExpiredToken</Code></Error>";
    OK(transfer.exchange->buffers->error_body.append(expired));
    OK(karu::transport::detail::credentials_expired(transfer));
    // A long error page ends the transfer; its start is kept for the message.
    karu::ErrorBody page;
    OK(page.append(std::string(karu::transport::kDrainLimit, 'x')));
    OK(!page.append("x"));
    EQ(page.text().size(), std::size_t{4096});
    page.clear();
    OK(page.append("again") && page.text() == "again");
    using karu::Backend;
    const auto refreshes = [](Backend backend, long status, std::string_view code) {
        return karu::transport::detail::credentials_expired(
            backend, status, "<Error><Code>" + std::string(code) + "</Code></Error>");
    };
    OK(refreshes(Backend::S3, 400, "ExpiredToken"));
    OK(refreshes(Backend::S3, 400, "InvalidToken"));
    OK(refreshes(Backend::S3, 403, "RequestExpired"));
    OK(!refreshes(Backend::S3, 400, "AuthorizationHeaderMalformed"));
    OK(!refreshes(Backend::S3, 403, "AccessDenied"));
    OK(!refreshes(Backend::S3, 404, "ExpiredToken"));
    OK(refreshes(Backend::Source, 400, "ExpiredToken"));
    OK(refreshes(Backend::Azure, 401, "InvalidAuthenticationInfo"));
    OK(refreshes(Backend::Azure, 403, "AuthenticationFailed"));
    OK(!refreshes(Backend::Azure, 403, "AuthorizationPermissionMismatch"));
    OK(!refreshes(Backend::Gcs, 403, "AccessDenied"));
    EQS(karu::transport::detail::s3_region("<Error><Region>eu-west-1</Region></Error>"),
        "eu-west-1");
    EQ(karu::transport::detail::retry_after_seconds("17", 0), 17);
    EQ(karu::transport::detail::retry_after_seconds("Wed, 21 Oct 2015 07:28:00 GMT", 1'445'412'420),
       60);
    EQ(karu::transport::detail::retry_after_seconds("invalid", 0), 0);

    std::array<std::byte, 24> payload{};
    std::array<std::byte, 6> first_part{};
    std::array<std::byte, 6> duplicate_part{};
    std::array<std::byte, 8> overlap_part{};
    std::array<std::byte, 6> final_part{};
    for (std::size_t index = 0; index < payload.size(); ++index)
        payload[index] = static_cast<std::byte>(index);

    karu::Transfer scattered;
    scattered.locator = std::make_shared<karu::Locator>(must_resolve("https://example.test/body"));
    scattered.length = payload.size();
    scattered.scattered = true;
    scattered.exchange = std::make_unique<karu::HttpExchange>();
    auto part = [](std::uint64_t offset, auto& buffer) {
        karu::Part value;
        value.relative_offset = offset;
        value.length = buffer.size();
        value.buffer = buffer.data();
        return value;
    };
    scattered.parts.push_back(part(0, first_part));
    scattered.parts.push_back(part(0, duplicate_part));
    scattered.parts.push_back(part(4, overlap_part));
    scattered.parts.push_back(part(18, final_part));

    OK(karu::transport::ensure_sink(scattered));
    OK(scattered.sink == nullptr);
    OK(scattered.scratch.empty());
    karu::transport::store_payload(scattered, payload.data(), 3);
    karu::transport::store_payload(scattered, payload.data() + 3, 8);
    karu::transport::store_payload(scattered, payload.data() + 11, 13);
    EQ(scattered.received, payload.size());
    OK(scattered.scratch.empty());
    OK(std::memcmp(first_part.data(), payload.data(), first_part.size()) == 0);
    OK(std::memcmp(duplicate_part.data(), payload.data(), duplicate_part.size()) == 0);
    OK(std::memcmp(overlap_part.data(), payload.data() + 4, overlap_part.size()) == 0);
    OK(std::memcmp(final_part.data(), payload.data() + 18, final_part.size()) == 0);

    for (std::size_t index = 0; index < payload.size(); ++index)
        payload[index] = static_cast<std::byte>(payload.size() - index);
    scattered.received = 0;
    scattered.scatter_cursor = 0;
    karu::transport::store_payload(scattered, payload.data(), payload.size());
    OK(std::memcmp(first_part.data(), payload.data(), first_part.size()) == 0);
    OK(std::memcmp(duplicate_part.data(), payload.data(), duplicate_part.size()) == 0);
    OK(std::memcmp(overlap_part.data(), payload.data() + 4, overlap_part.size()) == 0);
    OK(std::memcmp(final_part.data(), payload.data() + 18, final_part.size()) == 0);
}

void test_cpp_facade() {
    SECTION("C++ facade");
#ifndef _WIN32
    OK(karu::os::hard_links_unavailable(ENOTSUP));
    OK(karu::os::hard_links_unavailable(EOPNOTSUPP));
    OK(karu::os::hard_links_unavailable(ENOSYS));
    OK(karu::os::hard_links_unavailable(EPERM));
    OK(!karu::os::hard_links_unavailable(EEXIST));
    OK(!karu::os::hard_links_unavailable(EACCES));
#endif
    // A path that is not UTF-8 fails to open; on Windows it must not throw.
    karu::os::File invalid_path;
    const std::error_code invalid_error = invalid_path.open("karu-missing-\xff.bin");
    OK(static_cast<bool>(invalid_error));
#ifdef _WIN32
    OK(invalid_error == std::errc::illegal_byte_sequence);
#endif
    auto config = karu::Config::empty();
    OK(config.has_value());
    if (!config)
        return;
    OK(config->set("KARU_CONCURRENCY", "3"));
    auto client = karu::Client::create(*config);
    auto object = karu::Object::parse(fixture_path);
    OK(client.has_value());
    OK(object.has_value());
    if (!client || !object)
        return;
    // The C API would stop at the NUL and use the text before it.
    const std::string cut = std::string("data\0secret", 11);
    const auto refused = [](const auto& result) {
        return !result && result.error().status == KARU_ERR_INVALID &&
               result.error().message == "text contains a NUL character";
    };
    OK(refused(config->set("AWS_REGION", cut)));
    OK(refused(config->set_path("/vsis3/" + cut, "AWS_REGION", "eu-west-1")));
    OK(refused(karu::Object::parse(fixture_path + cut)));
    OK(refused(client->download(*object, cut)));
    std::array<std::byte, 1> one{};
    OK(refused(client->read_into(*object, 0, one, cut)));
    const karu::Read pinned{
        .object = &*object, .offset = 0, .destination = one, .tag = nullptr, .if_match = cut};
    OK(refused(client->submit(std::span(&pinned, 1))));
    auto matches = client->matches(*config);
    OK(matches.has_value() && *matches);
    OK(config->set("KARU_CONCURRENCY", "4"));
    matches = client->matches(*config);
    OK(matches.has_value() && !*matches);
    EQ(client->concurrency(), 3);
    OK(!object->is_remote());
    auto info = client->stat(*object);
    OK(info.has_value());
    if (info) {
        EQ(info->size, std::filesystem::file_size(fixture_path));
        OK(info->etag.empty());
    }
    auto window = karu::Object::parse("/vsisubfile/100_50," + fixture_path);
    OK(window.has_value());
    if (window) {
        auto window_info = client->stat(*window);
        OK(window_info.has_value() && window_info->size == 50);
        std::array<std::byte, 8> head{};
        std::array<std::byte, 8> tail{};
        auto ends = client->read_ends(*window, head, tail);
        OK(ends.has_value() && ends->size == 50);
        const auto expected = client->read(*window, 42, 8);
        OK(expected.has_value() && std::memcmp(tail.data(), expected->data(), tail.size()) == 0);
    }
    // Contiguous reads count as one transfer after coalescing.
    {
        std::array<std::byte, 10> a{};
        std::array<std::byte, 20> b{};
        std::array<std::byte, 30> c{};
        const std::array<karu::Read, 3> touching{{{&*object, 100, a, nullptr, {}},
                                                  {&*object, 110, b, nullptr, {}},
                                                  {&*object, 130, c, nullptr, {}}}};
        auto merged = client->submit(touching);
        OK(merged.has_value());
        if (merged) {
            for (auto event = merged->next(); event && event->state != karu::BatchState::end;
                 event = merged->next()) {
                EQ(event->status, KARU_OK);
            }
            for (const karu::Read& read : touching) {
                const auto expected = client->read(*object, read.offset, read.destination.size());
                OK(expected.has_value() && std::memcmp(read.destination.data(), expected->data(),
                                                       read.destination.size()) == 0);
            }
            auto stats = merged->stats();
            OK(stats.has_value());
            if (stats) {
                EQ(stats->transfers, 1u);
                EQ(stats->transfers_finished, 1u);
                EQ(stats->requested_bytes, 60u);
                EQ(stats->received_bytes, 60u);
                EQ(stats->retries, 0u);
                EQ(stats->new_connections, 0u);
            }
        }
    }
    // In a coalesced local read, only the range past the end fails.
    {
        const std::uint64_t size = std::filesystem::file_size(fixture_path);
        std::array<std::byte, 10> inside{};
        std::array<std::byte, 20> crossing{};
        int inside_tag = 0;
        int crossing_tag = 0;
        const std::array<karu::Read, 2> near_end{
            {{&*object, size - 20, inside, &inside_tag, {}},
             {&*object, size - 10, crossing, &crossing_tag, {}}}};
        auto merged = client->submit(near_end);
        OK(merged.has_value());
        const auto expected = client->read(*object, size - 20, 20);
        OK(expected.has_value());
        int events = 0;
        while (merged && expected) {
            auto event = merged->next();
            OK(event.has_value());
            if (!event || event->state == karu::BatchState::end)
                break;
            ++events;
            if (event->tag == &inside_tag) {
                EQ(event->status, KARU_OK);
                EQ(event->bytes_read, inside.size());
                OK(std::memcmp(inside.data(), expected->data(), inside.size()) == 0);
            } else {
                OK(event->tag == &crossing_tag);
                EQ(event->status, KARU_ERR_RANGE);
                EQ(event->bytes_read, 10u);
                OK(!event->message.empty());
                OK(std::memcmp(crossing.data(), expected->data() + 10, 10) == 0);
            }
        }
        EQ(events, 2);
        if (merged) {
            auto stats = merged->stats();
            OK(stats.has_value() && stats->transfers == 1);
        }
    }
    auto bytes = client->read(*object, 17, 23);
    OK(bytes.has_value());
    if (bytes)
        EQ(bytes->size(), 23u);

    std::array<std::byte, 1> conditioned{};
    const karu::Read local_condition{&*object, 0, conditioned, nullptr, "\"etag\""};
    auto unsupported = client->submit(std::span(&local_condition, 1));
    OK(unsupported.has_value());
    if (unsupported) {
        auto event = unsupported->next();
        OK(event.has_value());
        if (event) {
            EQ(event->status, KARU_ERR_UNSUPPORTED);
            OK(!event->message.empty());
        }
    }

    std::array<std::byte, 8> first{};
    std::array<std::byte, 8> second{};
    const karu::Read reads[] = {
        {&*object, 0, first, reinterpret_cast<void*>(1), {}},
        {&*object, 64, second, reinterpret_cast<void*>(2), {}},
    };
    karu::SubmitOptions submit_options;
    submit_options.coalesce_gap = 0;
    auto batch = client->submit(reads, submit_options);
    OK(batch.has_value());
    int ready = 0;
    while (batch) {
        auto event = batch->next();
        OK(event.has_value());
        if (!event || event->state == karu::BatchState::end)
            break;
        if (event->state == karu::BatchState::ready) {
            EQ(event->status, KARU_OK);
            ++ready;
        }
    }
    EQ(ready, 2);

    const auto download_path = std::filesystem::temp_directory_path() /
                               ("karu_download_" + std::to_string(karu::os::pid()) + ".bin");
    std::error_code ignored;
    std::filesystem::remove(download_path, ignored);
    const karu::DownloadOptions download_options{
        .chunk_size = 257,
        .parallelism = 3,
        .overwrite = false,
    };
    auto downloaded = client->download(*object, download_path.string(), download_options);
    OK(downloaded.has_value());
    if (downloaded) {
        EQ(downloaded->size, std::filesystem::file_size(fixture_path));
        EQ(downloaded->downloaded, downloaded->size);
        EQ(downloaded->received_bytes, downloaded->size);
        OK(downloaded->etag.empty());
        std::ifstream input(download_path, std::ios::binary);
        const std::vector<unsigned char> copy((std::istreambuf_iterator<char>(input)),
                                              std::istreambuf_iterator<char>());
        std::ifstream original(fixture_path, std::ios::binary);
        const std::vector<unsigned char> expected((std::istreambuf_iterator<char>(original)),
                                                  std::istreambuf_iterator<char>());
        OK(copy == expected);
    }
    auto existing = client->download(*object, download_path.string(), download_options);
    OK(!existing.has_value() && existing.error().status == KARU_ERR_IO);
    OK(!existing.has_value() &&
       existing.error().message.find("destination already exists") != std::string::npos);
    auto replacement_options = download_options;
    replacement_options.overwrite = true;
    auto replaced = client->download(*object, download_path.string(), replacement_options);
    OK(replaced.has_value());
    std::filesystem::remove(download_path, ignored);
    if (window) {
        auto window_download = client->download(*window, download_path.string(), download_options);
        OK(window_download.has_value() && window_download->size == 50);
        if (window_download) {
            std::ifstream input(download_path, std::ios::binary);
            const std::vector<unsigned char> copy((std::istreambuf_iterator<char>(input)),
                                                  std::istreambuf_iterator<char>());
            std::ifstream original(fixture_path, std::ios::binary);
            original.seekg(100);
            std::vector<unsigned char> expected(50);
            original.read(reinterpret_cast<char*>(expected.data()), expected.size());
            OK(copy == expected);
        }
        std::filesystem::remove(download_path, ignored);
    }
}

void test_long_local_paths() {
    SECTION("local paths past MAX_PATH");
    namespace fs = std::filesystem;
    using karu::os::long_path;
#ifdef _WIN32
    // Only paths CreateDirectoryW would refuse gain the prefix, and they are made absolute first.
    const std::wstring leaf(250, L'x');
    OK(long_path(LR"(C:\short\a.bin)") == fs::path(LR"(C:\short\a.bin)"));
    OK(long_path(L"C:/a/../" + leaf).native() == LR"(\\?\C:\)" + leaf);
    OK(long_path(L"//server/share/" + leaf).native() == LR"(\\?\UNC\server\share\)" + leaf);
    OK(long_path(LR"(\\?\C:\)" + leaf).native() == LR"(\\?\C:\)" + leaf);
#else
    OK(long_path("/" + std::string(300, 'x')) == fs::path("/" + std::string(300, 'x')));
#endif

    // The file path takes about 300 characters past the temporary directory, as a
    // TACO level file under a 247-byte folder does; no component passes 255 bytes.
    const fs::path root =
        fs::temp_directory_path() / ("karu_long_" + std::to_string(karu::os::pid()));
    const fs::path outer = root / std::string(120, 'd');
    const fs::path inner = outer / std::string(120, 'e');
    const fs::path file = inner / (std::string(40, 'f') + ".bin");
    const fs::path copy = inner / (std::string(40, 'c') + ".bin");
    OK(file.native().size() > 300);
    std::error_code error;
    for (const fs::path& directory : {root, outer, inner}) {
        fs::create_directory(long_path(directory), error);
        OK(!error);
    }
    std::vector<unsigned char> data(4096);
    for (std::size_t index = 0; index < data.size(); ++index)
        data[index] = static_cast<unsigned char>(index * 13 + 5);
    {
        std::ofstream output(long_path(file), std::ios::binary);
        output.write(reinterpret_cast<const char*>(data.data()),
                     static_cast<std::streamsize>(data.size()));
        OK(output.good());
    }
    const auto utf8 = [](const std::u8string& text) {
        return std::string(reinterpret_cast<const char*>(text.data()), text.size());
    };

    auto config = karu::Config::empty();
    OK(config.has_value());
    if (!config)
        return;
    auto client = karu::Client::create(*config);
    OK(client.has_value());
    if (!client)
        return;
    for (const std::string& name : {utf8(file.u8string()), utf8(file.generic_u8string()),
                                    "file://" + utf8(file.generic_u8string())}) {
        auto object = karu::Object::parse(name);
        OK(object.has_value());
        if (!object)
            continue;
        auto info = client->stat(*object);
        OK(info.has_value() && info->size == data.size());
        auto range = client->read(*object, 1000, 16);
        OK(range.has_value() && std::memcmp(range->data(), data.data() + 1000, 16) == 0);
        std::array<std::byte, 8> head{};
        std::array<std::byte, 8> tail{};
        auto ends = client->read_ends(*object, head, tail);
        OK(ends.has_value() && ends->size == data.size());
        OK(std::memcmp(head.data(), data.data(), head.size()) == 0);
        OK(std::memcmp(tail.data(), data.data() + data.size() - tail.size(), tail.size()) == 0);
    }

    // A download publishes beside a long destination.
    auto object = karu::Object::parse(utf8(file.generic_u8string()));
    OK(object.has_value());
    if (object) {
        const karu::DownloadOptions options{
            .chunk_size = 1000, .parallelism = 2, .overwrite = false};
        auto downloaded = client->download(*object, utf8(copy.generic_u8string()), options);
        OK(downloaded.has_value() && downloaded->size == data.size());
        auto again = client->download(*object, utf8(copy.generic_u8string()), options);
        OK(!again.has_value() &&
           again.error().message.find("destination already exists") != std::string::npos);
        auto replaced = client->download(*object, utf8(copy.generic_u8string()),
                                         {.chunk_size = 1000, .parallelism = 2, .overwrite = true});
        OK(replaced.has_value());
        std::ifstream input(long_path(copy), std::ios::binary);
        const std::vector<unsigned char> copied((std::istreambuf_iterator<char>(input)),
                                                std::istreambuf_iterator<char>());
        OK(copied == data);
    }

    for (const fs::path& path : {copy, file, inner, outer, root})
        fs::remove(long_path(path), error);
}

} // namespace karu::test
