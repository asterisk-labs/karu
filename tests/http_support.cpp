#include "http_support.hpp"

#include <cstdio>
#include <system_error>

namespace karu::test {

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
                  std::span<unsigned char> destination, const char* if_match) {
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

karu_status size_of(karu_client* client, const std::string& uri, std::uint64_t& size) {
    karu_locator* locator = nullptr;
    const karu_status resolved = karu_resolve(uri.c_str(), &locator);
    if (resolved != KARU_OK)
        return resolved;
    const karu_status status = karu_client_size(client, locator, &size);
    karu_locator_free(locator);
    return status;
}

karu_status download(karu_client* client, const std::string& uri,
                     const std::filesystem::path& destination,
                     const karu_download_options& options) {
    karu_locator* locator = nullptr;
    const karu_status resolved = karu_resolve(uri.c_str(), &locator);
    if (resolved != KARU_OK)
        return resolved;
    const karu_status status =
        karu_client_download(client, locator, destination.string().c_str(), &options, nullptr);
    karu_locator_free(locator);
    return status;
}

TestClient::TestClient(const Options& options) {
    karu_config* config = nullptr;
    check(karu_config_create_empty(&config) == KARU_OK, "create config");
    for (const auto& [name, value] : options)
        check(karu_config_set_option(config, name, value.c_str()) == KARU_OK, name);
    check(karu_client_create(config, &client_) == KARU_OK, "create client");
    karu_config_free(config);
}

bool has_temporary_for(const std::filesystem::path& destination) {
    std::error_code error;
    for (const auto& entry :
         std::filesystem::directory_iterator(destination.parent_path(), error)) {
        if (entry.path().filename().string().starts_with(".karu-"))
            return true;
    }
    return false;
}

} // namespace karu::test
